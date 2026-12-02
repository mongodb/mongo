// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/topology/add_shard_coordinator.h"

#include "mongo/db/generic_argument_util.h"
#include "mongo/db/global_catalog/ddl/configsvr_coordinator_service.h"
#include "mongo/db/global_catalog/ddl/sharded_ddl_commands_gen.h"
#include "mongo/db/global_catalog/ddl/sharding_catalog_manager.h"
#include "mongo/db/global_catalog/ddl/sharding_ddl_util.h"
#include "mongo/db/shard_role/ddl/list_collections_gen.h"
#include "mongo/db/shard_role/shard_catalog/participant_block_gen.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/db/sharding_environment/sharding_api_d_params_gen.h"
#include "mongo/db/sharding_environment/sharding_feature_flags_gen.h"
#include "mongo/db/sharding_environment/sharding_initialization_mongod.h"
#include "mongo/db/sharding_environment/sharding_logging.h"
#include "mongo/db/sharding_environment/sharding_task_executor.h"
#include "mongo/db/topology/add_shard_gen.h"
#include "mongo/db/topology/sharding_state.h"
#include "mongo/db/topology/topology_change_helpers.h"
#include "mongo/db/topology/user_write_block/user_writes_critical_section_document_gen.h"
#include "mongo/db/topology/vector_clock/vector_clock_mutable.h"
#include "mongo/executor/network_interface_factory.h"
#include "mongo/executor/network_interface_thread_pool.h"
#include "mongo/executor/scoped_task_executor.h"
#include "mongo/executor/thread_pool_task_executor.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/future_util.h"
#include "mongo/util/uuid.h"

#include <fmt/format.h>

namespace mongo {

namespace {
static constexpr size_t kMaxFailedRetryCount = 3;
static const Backoff kExponentialBackoff(Seconds(1), Milliseconds::max());
static constexpr auto kBlockFCVDocumentId = "block_fcv_changes";
}  // namespace

MONGO_FAIL_POINT_DEFINE(hangAfterLockingNewShard);
MONGO_FAIL_POINT_DEFINE(hangAfterShardingInitialization);
MONGO_FAIL_POINT_DEFINE(hangAfterDrainingDDLOperations);

AddShardCoordinator::AddShardCoordinator(ShardingCoordinatorService* service,
                                         const BSONObj& initialState)
    : RecoverableShardingDDLCoordinator(service, "AddShardCoordinator", initialState),
      _critSecReason(BSON("addShard" << "")) {
    auto net = executor::makeNetworkInterface("AddShardCoordinator-TaskExecutor");
    auto netPtr = net.get();
    _executorWithoutGossip =
        executor::ShardingTaskExecutor::create(executor::ThreadPoolTaskExecutor::create(
            std::make_unique<executor::NetworkInterfaceThreadPool>(netPtr), std::move(net)));
    _executorWithoutGossip->startup();
}

ExecutorFuture<void> AddShardCoordinator::_runImpl(
    std::shared_ptr<executor::ScopedTaskExecutor> executor,
    const CancellationToken& token) noexcept {
    return ExecutorFuture<void>(**executor)
        .then([this, executor] { _setGossipingExecutor(**executor); })
        .then(_buildPhaseHandler(
            Phase::kCheckLocalPreconditions,
            [this, _ = shared_from_this()](auto* opCtx) {
                // TODO(SERVER-97816): Remove this call after old add shard path does not exist
                // anymore
                topology_change_helpers::resetDDLBlockingForTopologyChangeIfNeeded(opCtx);

                _verifyInput();

                const auto existingShard = topology_change_helpers::getExistingShard(
                    opCtx,
                    _doc.getConnectionString(),
                    _doc.getProposedName(),
                    *ShardingCatalogManager::get(opCtx)->localCatalogClient());
                if (existingShard.has_value()) {
                    _doc.setChosenName(existingShard.value().getName());
                    _enterPhase(AddShardCoordinatorPhaseEnum::kFinal);
                }
            }))
        .onError([](const Status& status) { return status; })
        .then(_buildPhaseHandler(
            Phase::kCheckShardPreconditions,
            [this, &token, _ = shared_from_this(), executor](auto* opCtx) {
                auto& targeter = _getTargeter(opCtx);
                uassertStatusOK(_runWithRetries(
                    [&]() {
                        topology_change_helpers::validateHostAsShard(
                            opCtx,
                            targeter,
                            _doc.getConnectionString(),
                            _doc.getIsConfigShard(),
                            _getExecutorForRemoteCommand());
                    },
                    executor,
                    token));

                std::string shardName =
                    topology_change_helpers::createShardName(opCtx,
                                                             _getTargeter(opCtx),
                                                             _doc.getIsConfigShard(),
                                                             _doc.getProposedName(),
                                                             _getExecutorForRemoteCommand());

                _doc.setChosenName(shardName);

                // Assign a UUID for the new shard when the feature flag is enabled.
                if (!_doc.getShardUuid().has_value() &&
                    feature_flags::gFeatureFlagAssignUUIDToShard.isEnabled(
                        VersionContext::getDecoration(opCtx),
                        serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
                    if (_doc.getIsConfigShard()) {
                        // For config-shard transitions, reuse the UUID already stored in the
                        // config server's shard identity document.
                        auto shardIdentityDoc =
                            ShardingInitializationMongoD::getShardIdentityDoc(opCtx);
                        tassert(10964202,
                                "Config server is missing shard identity document",
                                shardIdentityDoc);
                        tassert(10964203,
                                "Config server's shard identity is missing UUID",
                                shardIdentityDoc->getUuid().has_value());
                        _doc.setShardUuid(*shardIdentityDoc->getUuid());
                    } else {
                        _doc.setShardUuid(UUID::gen());
                    }
                }

                // Check if the replicaset has any residue sharding related data
                if (!_doc.getIsConfigShard()) {
                    uassert(ErrorCodes::IllegalOperation,
                            fmt::format("Can't add shard {} because the replica set already "
                                        "contains sharding data",
                                        _doc.getConnectionString().toString()),
                            !_hasShardingDataOnReplicaSet(opCtx));
                }

                _blockFCVChangesOnReplicaSet(opCtx);

                auto isWriteBlockedNewReplicaSet = _tryBlockNewReplicaSet(opCtx, targeter);

                hangAfterLockingNewShard.pauseWhileSet(opCtx);

                // (Generic FCV reference): These FCV checks should exist across LTS binary
                // versions.
                const auto currentFCV =
                    serverGlobalParams.featureCompatibility.acquireFCVSnapshot().getVersion();
                tassert(10644526,
                        "Expected the FCV to be latest, lastContinuous or lastLTS during addShard",
                        currentFCV == multiversion::GenericFCV::kLatest ||
                            currentFCV == multiversion::GenericFCV::kLastContinuous ||
                            currentFCV == multiversion::GenericFCV::kLastLTS);

                _setFCVOnReplicaSet(opCtx, currentFCV, isWriteBlockedNewReplicaSet);

                const auto host = uassertStatusOK(
                    Grid::get(opCtx)->shardRegistry()->getConfigShard()->getTargeter()->findHost(
                        opCtx, ReadPreferenceSetting{ReadPreference::PrimaryOnly}, {}));

                uassertStatusOK(_runWithRetries(
                    [&]() {
                        ShardsvrCheckCanConnectToConfigServer cmd(host);
                        cmd.setDbName(DatabaseName::kAdmin);
                        uassertStatusOK(topology_change_helpers::runCommandForAddShard(
                                            opCtx,
                                            _getTargeter(opCtx),
                                            DatabaseName::kAdmin,
                                            cmd.toBSON(),
                                            _getExecutorForRemoteCommand())
                                            .commandStatus);
                    },
                    executor,
                    token));
            }))
        .then(_buildPhaseHandler(
            Phase::kPrepareNewShard,
            [this, _ = shared_from_this()](auto* opCtx) {
                auto& targeter = _getTargeter(opCtx);

                // Make sure we are the primary before dropping sessions collection.
                // Check SERVER-113077 for a detailed reasoning
                sharding_ddl_util::performNoopMajorityWriteLocally(opCtx);

                _dropSessionsCollection(opCtx);

                _installShardIdentity(opCtx);
                hangAfterShardingInitialization.pauseWhileSet(opCtx);

                const auto fcvSnapshot =
                    serverGlobalParams.featureCompatibility.acquireFCVSnapshot();
                tassert(10951700,
                        "Expected the FCV to be initialized during addShard",
                        fcvSnapshot.isVersionInitialized());

                if (feature_flags::gFeatureFlagPreventDirectShardDDLsDuringPromotion.isEnabled(
                        VersionContext::getDecoration(opCtx),
                        serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
                    _drainOngoingDDLOperations(opCtx);
                    hangAfterDrainingDDLOperations.pauseWhileSet(opCtx);
                }

                _doc.setPreExistingDatabasesOnPromotion(
                    topology_change_helpers::getDBNamesListFromReplicaSet(
                        opCtx, targeter, _getExecutorForRemoteCommand()));

                if (_doc.getIsConfigShard()) {
                    return;
                }

                topology_change_helpers::getClusterTimeKeysFromReplicaSet(
                    opCtx, targeter, _getExecutorForRemoteCommand());

                _standardizeClusterParameters(opCtx);
            }))
        .then(_buildPhaseHandler(
            Phase::kEnterCriticalSection,
            [this, _ = shared_from_this()](auto* opCtx) {
                return feature_flags::gAuthoritativeShardsDDL.isEnabled(
                    VersionContext::getDecoration(opCtx),
                    serverGlobalParams.featureCompatibility.acquireFCVSnapshot());
            },
            [this, &token, _ = shared_from_this(), executor](auto* opCtx) {
                auto& targeter = _getTargeter(opCtx);
                const auto dbs = _doc.getPreExistingDatabasesOnPromotion();
                for (const auto& database : dbs) {
                    ShardsvrParticipantBlock blockCRUDOperationsRequest(
                        NamespaceString::makeCollectionlessShardsvrParticipantBlockNSS(database));
                    blockCRUDOperationsRequest.setBlockType(
                        mongo::CriticalSectionBlockTypeEnum::kReadsAndWrites);
                    blockCRUDOperationsRequest.setReason(_critSecReason);
                    blockCRUDOperationsRequest.setClearShardCatalogCache(false);
                    const auto session = getNewSession(opCtx);
                    generic_argument_util::setMajorityWriteConcern(blockCRUDOperationsRequest);
                    generic_argument_util::setOperationSessionInfo(blockCRUDOperationsRequest,
                                                                   session);

                    uassertStatusOK(topology_change_helpers::runCommandForAddShard(
                                        opCtx,
                                        targeter,
                                        database,
                                        blockCRUDOperationsRequest.toBSON(),
                                        _getExecutorForRemoteCommand())
                                        .commandStatus);
                }
            }))
        .then(_buildPhaseHandler(
            Phase::kCommit,
            [this, &token, _ = shared_from_this(), executor](auto* opCtx) {
                auto& targeter = _getTargeter(opCtx);
                auto dbList = _doc.getPreExistingDatabasesOnPromotion();

                topology_change_helpers::blockDDLCoordinatorsAndDrain(
                    opCtx, /*persistRecoveryDocument=*/false);

                auto& shardingCatalogManager = *ShardingCatalogManager::get(opCtx);

                auto clusterCardinalityParameterLock =
                    shardingCatalogManager.acquireClusterCardinalityParameterLockForTopologyChange(
                        opCtx);
                auto shardMembershipLock =
                    shardingCatalogManager.acquireShardMembershipLockForTopologyChange(opCtx);

                ShardType shard;
                shard.setName(std::string{*_doc.getChosenName()});
                shard.setUuid(_doc.getShardUuid());
                shard.setHost(targeter.connectionString().toString());

                auto newTopologyTime = VectorClockMutable::get(opCtx)->tickClusterTime(1);
                shard.setTopologyTime(newTopologyTime.asTimestamp());

                bool generatePlacementHistoryInitMetadata = [&] {
                    if (feature_flags::gFeatureFlagChangeStreamPreciseShardTargeting.isEnabled(
                            VersionContext::getDecoration(opCtx),
                            serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
                        return _isFirstShard(opCtx);
                    }
                    return false;
                }();

                {
                    const auto originalWC = opCtx->getWriteConcern();
                    ScopeGuard resetWCGuard([&] { opCtx->setWriteConcern(originalWC); });

                    opCtx->setWriteConcern(defaultMajorityWriteConcernDoNotUse());
                    try {
                        topology_change_helpers::addShardInTransaction(
                            opCtx,
                            shard,
                            std::move(dbList),
                            generatePlacementHistoryInitMetadata,
                            _getExecutorForRemoteCommand());
                    } catch (const ExceptionFor<ErrorCodes::DuplicateKey>&) {
                        // If this happens, it means something happened in the previous try after
                        // doing the transaction, so it's okay to swallow the duplicate key
                        // exception on the next try.
                    }
                }

                // V2 Change stream readers consuming events from a promoted replica set that
                // predate this commit need to receive a notification about the presence of new
                // metadata in config.placementHistory to execute proper retargeting.
                if (generatePlacementHistoryInitMetadata) {
                    auto& targeter = _getTargeter(opCtx);
                    ShardsvrNotifyShardingEventRequest request(
                        notify_sharding_event::kPlacementHistoryMetadataChanged,
                        PlacementHistoryMetadataChanged(newTopologyTime.asTimestamp()).toBSON());
                    request.setDbName(DatabaseName::kAdmin);
                    const auto session = getNewSession(opCtx);
                    generic_argument_util::setMajorityWriteConcern(request);
                    generic_argument_util::setOperationSessionInfo(request, session);
                    uassertStatusOK(topology_change_helpers::runCommandForAddShard(
                                        opCtx,
                                        targeter,
                                        DatabaseName::kAdmin,
                                        request.toBSON(),
                                        _getExecutorForRemoteCommand())
                                        .commandStatus);
                }

                if (feature_flags::gAuthoritativeShardsDDL.isEnabled(
                        VersionContext::getDecoration(opCtx),
                        serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
                    const auto dbs = _doc.getPreExistingDatabasesOnPromotion();

                    for (const auto& dbName : dbs) {
                        auto database = shardingCatalogManager.localCatalogClient()->getDatabase(
                            opCtx, dbName, repl::ReadConcernArgs::kLocal);
                        const auto& session = getNewSession(opCtx);
                        sharding_ddl_util::commitCreateDatabaseMetadataToShardCatalog(
                            opCtx,
                            database,
                            session,
                            std::make_shared<executor::ScopedTaskExecutor>(
                                _getExecutorForRemoteCommand()),
                            token);
                    }
                }

                BSONObjBuilder shardDetails;
                shardDetails.append("name", shard.getName());
                shardDetails.append("host", shard.getHost());

                ShardingLogging::get(opCtx)->logChange(opCtx,
                                                       "addShard",
                                                       NamespaceString::kEmpty,
                                                       shardDetails.obj(),
                                                       defaultMajorityWriteConcernDoNotUse(),
                                                       shardingCatalogManager.localConfigShard(),
                                                       shardingCatalogManager.localCatalogClient());

                auto shardRegistry = Grid::get(opCtx)->shardRegistry();
                shardRegistry->reload(opCtx);
                tassert(9870601,
                        "Shard not found in ShardRegistry after committing addShard",
                        shardRegistry->getShard(opCtx, shard.getName()).isOK());

                topology_change_helpers::
                    hangAddShardBeforeUpdatingClusterCardinalityParameterFailpoint(opCtx);

                shardMembershipLock.unlock();

                topology_change_helpers::updateClusterCardinalityParameter(
                    clusterCardinalityParameterLock, opCtx);
            }))
        .then(_buildPhaseHandler(
            Phase::kExitCriticalSection,
            [this, _ = shared_from_this()](auto* opCtx) {
                return feature_flags::gAuthoritativeShardsDDL.isEnabled(
                    VersionContext::getDecoration(opCtx),
                    serverGlobalParams.featureCompatibility.acquireFCVSnapshot());
            },
            [this, &token, _ = shared_from_this(), executor](auto* opCtx) {
                auto& targeter = _getTargeter(opCtx);
                const auto dbs = _doc.getPreExistingDatabasesOnPromotion();
                for (const auto& database : dbs) {
                    ShardsvrParticipantBlock unblockCRUDOperationsRequest(
                        NamespaceString::makeCollectionlessShardsvrParticipantBlockNSS(database));
                    unblockCRUDOperationsRequest.setBlockType(
                        mongo::CriticalSectionBlockTypeEnum::kUnblock);
                    unblockCRUDOperationsRequest.setReason(_critSecReason);
                    unblockCRUDOperationsRequest.setClearShardCatalogCache(false);
                    const auto session = getNewSession(opCtx);
                    generic_argument_util::setMajorityWriteConcern(unblockCRUDOperationsRequest);
                    generic_argument_util::setOperationSessionInfo(unblockCRUDOperationsRequest,
                                                                   session);

                    uassertStatusOK(topology_change_helpers::runCommandForAddShard(
                                        opCtx,
                                        targeter,
                                        database,
                                        unblockCRUDOperationsRequest.toBSON(),
                                        _getExecutorForRemoteCommand())
                                        .commandStatus);
                }
            }))
        .then(_buildPhaseHandler(
            Phase::kCleanup,
            [this, _ = shared_from_this(), executor](auto* opCtx) {
                ConfigsvrCoordinatorService::getService(opCtx)->waitForAllOngoingCoordinatorsOfType(
                    opCtx, ConfigsvrCoordinatorTypeEnum::kSetUserWriteBlockMode);
                topology_change_helpers::propagateClusterUserWriteBlockToReplicaSet(
                    opCtx, _getTargeter(opCtx), _getExecutorForRemoteCommand());
                const bool isAuthoritative = _doc.getAuthoritativeMetadataAccessLevel() >=
                    AuthoritativeMetadataAccessLevelEnum::kWritesAllowed;
                _unblockFCVChangesOnNewShard(opCtx, isAuthoritative);
                topology_change_helpers::unblockDDLCoordinators(opCtx,
                                                                /*removeRecoveryDocument=*/false);
            }))
        .then(_buildPhaseHandler(Phase::kFinal,
                                 [this, _ = shared_from_this()](auto* opCtx) {
                                     // If we reach the final phase that means we added a shard (or
                                     // was already added).
                                     // If we were not able to add anything then an assert should
                                     // had been thrown earlier.
                                     tassert(ErrorCodes::OperationFailed,
                                             "Final state is reached but no name was chosen.",
                                             _doc.getChosenName().has_value());

                                     repl::ReplClientInfo::forClient(opCtx->getClient())
                                         .setLastOpToSystemLastOpTime(opCtx);

                                     _result = std::string{_doc.getChosenName().value()};
                                 }))
        .onError([this, _ = shared_from_this()](const Status& status) {
            if ((!_mustAlwaysMakeProgress() ||
                 _doc.getPhase() == Phase::kCheckShardPreconditions) &&
                (!_isRetriableErrorForDDLCoordinator(status) || _giveUpTrying)) {
                auto opCtxHolder = makeOperationContext();
                auto* opCtx = opCtxHolder.get();
                triggerCleanup(opCtx, status);
            }

            return status;
        });
}

std::shared_ptr<executor::TaskExecutor> AddShardCoordinator::_getExecutorForRemoteCommand() const {
    if (_doc.getPhase() >= Phase::kPrepareNewShard) {
        tassert(11595701, "Gossiping executor is not yet available", _executorWithGossip);
        return _executorWithGossip;
    } else {
        return _executorWithoutGossip;
    }
}

void AddShardCoordinator::_installShardIdentity(OperationContext* opCtx) {
    auto& targeter = _getTargeter(opCtx);
    if (_doc.getIsConfigShard()) {
        // During a promotion to sharded, the config server will have a shard identity but with the
        // `deferShardingIntiialization` flag set. If this is the case, we remove it here to trigger
        // sharding initialization.
        auto shardIdentityDoc = ShardingInitializationMongoD::getShardIdentityDoc(opCtx);
        tassert(10964201, "Config server is missing shard identity document", shardIdentityDoc);
        if (shardIdentityDoc->getDeferShardingInitialization().value_or(false)) {
            shardIdentityDoc->setDeferShardingInitialization(boost::none);
            topology_change_helpers::updateShardIdentity(opCtx, *shardIdentityDoc);
            ShardingState::get(opCtx)->awaitClusterRoleRecovery().get();
        }
    } else {
        // On shard servers, we write a new shard identity which will also trigger sharding
        // initialization on the new shard.
        boost::optional<APIParameters> apiParameters;
        if (const auto params = _doc.getApiParams(); params.has_value()) {
            apiParameters = APIParameters::fromBSON(params.value());
        }

        const auto shardIdentity = topology_change_helpers::createShardIdentity(
            opCtx, std::string{*_doc.getChosenName()}, _doc.getShardUuid());

        topology_change_helpers::installShardIdentity(opCtx,
                                                      shardIdentity,
                                                      targeter,
                                                      apiParameters,
                                                      _osiGenerator(),
                                                      _getExecutorForRemoteCommand());
    }
}

void AddShardCoordinator::_dropBlockFCVChangesCollection(OperationContext* opCtx) {
    auto& targeter = _getTargeter(opCtx);
    auto dropCommand = BSON("drop" << NamespaceString::kBlockFCVChangesNamespace.coll()
                                   << "writeConcern" << BSON("w" << "majority"));
    auto dropCommandResponse = topology_change_helpers::runCommandForAddShard(
        opCtx, targeter, DatabaseName::kConfig, dropCommand, _getExecutorForRemoteCommand());
    uassertStatusOK(dropCommandResponse.commandStatus);
}

ExecutorFuture<void> AddShardCoordinator::_cleanupOnAbort(
    std::shared_ptr<executor::ScopedTaskExecutor> executor,
    const CancellationToken& token,
    const Status& status) noexcept {
    return ExecutorFuture<void>(**executor)
        .then([this, executor] { _setGossipingExecutor(**executor); })
        .then([this, token, status, executor, _ = shared_from_this()] {
            // The replicaset might not be reachable (might be the reason why we are here), so
            // try to restore it a couple of times, then give up and keep the configserver
            // consistent.
            std::ignore = _runWithRetries(
                [this, _ = shared_from_this()]() {
                    const auto opCtxHolder = makeOperationContext();
                    auto* opCtx = opCtxHolder.get();

                    if (!_doc.getIsConfigShard() &&
                        _doc.getOriginalUserWriteBlockingLevel().has_value()) {
                        _restoreUserWrites(opCtx);
                    }
                    _dropBlockFCVChangesCollection(opCtx);
                },
                executor,
                token);

            const auto opCtxHolder = makeOperationContext();
            auto* opCtx = opCtxHolder.get();

            topology_change_helpers::unblockDDLCoordinators(opCtx,
                                                            /*removeRecoveryDocument=*/false);
            topology_change_helpers::removeReplicaSetMonitor(opCtx, _doc.getConnectionString());
        });
}

bool AddShardCoordinator::isInCriticalSection(Phase phase) const {
    return phase >= Phase::kEnterCriticalSection && phase <= Phase::kExitCriticalSection;
}

void AddShardCoordinator::checkIfOptionsConflict(const BSONObj& stateDoc) const {
    // Only one add shard can run at any time, so all the user supplied parameters must match.
    const auto otherDoc = AddShardCoordinatorDocument::parse(
        stateDoc, IDLParserContext("AddShardCoordinatorDocument"));

    const auto optionsMatch = [&] {
        std::lock_guard lk(_docMutex);
        auto apiParamsMatch = [&]() -> bool {
            // Either both initialized or neither
            if (_doc.getApiParams().is_initialized() != otherDoc.getApiParams().is_initialized())
                return false;
            // If neither initialized, they match
            if (!_doc.getApiParams().is_initialized())
                return true;
            // If both are initialized, check the actual params
            return APIParameters::fromBSON(_doc.getApiParams().value()) ==
                APIParameters::fromBSON(otherDoc.getApiParams().value());
        };
        return _doc.getConnectionString() == otherDoc.getConnectionString() &&
            _doc.getProposedName() == otherDoc.getProposedName() && apiParamsMatch();
    }();

    uassert(ErrorCodes::ConflictingOperationInProgress,
            str::stream() << "Another addShard with different arguments is already running with "
                             "different options",
            optionsMatch);
}

const std::string& AddShardCoordinator::getResult(OperationContext* opCtx) const {
    const_cast<AddShardCoordinator*>(this)->getCompletionFuture().get(opCtx);
    tassert(10644527, "Expected _result to be initialized", _result.is_initialized());
    return *_result;
}

bool AddShardCoordinator::canAlwaysStartWhenUserWritesAreDisabled() const {
    return true;
}

std::shared_ptr<AddShardCoordinator> AddShardCoordinator::create(
    OperationContext* opCtx,
    const FixedFCVRegion& fcvRegion,
    const mongo::ConnectionString& target,
    boost::optional<std::string> name,
    bool isConfigShard) {
    auto coordinatorDoc = AddShardCoordinatorDocument();
    coordinatorDoc.setConnectionString(target);
    coordinatorDoc.setIsConfigShard(isConfigShard);
    coordinatorDoc.setProposedName(name);
    coordinatorDoc.setPreExistingDatabasesOnPromotion(std::vector<mongo::DatabaseName>());
    auto metadata = ShardingCoordinatorMetadata(
        {{NamespaceString::kConfigsvrShardsNamespace, CoordinatorTypeEnum::kAddShard}});
    auto fwdOpCtx = metadata.getForwardableOpMetadata();
    if (!fwdOpCtx) {
        fwdOpCtx = ForwardableOperationMetadata(opCtx);
    }
    fwdOpCtx->setMayBypassWriteBlocking(true);
    metadata.setForwardableOpMetadata(fwdOpCtx);
    coordinatorDoc.setShardingCoordinatorMetadata(metadata);

    const auto apiParameters = APIParameters::get(opCtx);
    if (apiParameters.getParamsPassed()) {
        coordinatorDoc.setApiParams(apiParameters.toBSON());
    }

    return checked_pointer_cast<AddShardCoordinator>(
        ShardingCoordinatorService::getService(opCtx)->getOrCreateInstance(
            opCtx, coordinatorDoc.toBSON(), fcvRegion));
}

bool AddShardCoordinator::_mustAlwaysMakeProgress() {
    return _doc.getPhase() >= Phase::kCheckShardPreconditions;
}

// TODO (SPM-4017): these changes should be done on the cluster command level.
void AddShardCoordinator::_verifyInput() const {
    uassert(ErrorCodes::BadValue, "Invalid connection string", _doc.getConnectionString());

    if (_doc.getConnectionString().type() != ConnectionString::ConnectionType::kStandalone &&
        _doc.getConnectionString().type() != ConnectionString::ConnectionType::kReplicaSet) {
        uasserted(ErrorCodes::FailedToParse,
                  str::stream() << "Invalid connection string "
                                << _doc.getConnectionString().toString());
    }

    uassert(ErrorCodes::BadValue,
            "shard name cannot be empty",
            !_doc.getProposedName() || !_doc.getProposedName()->empty());
}

bool AddShardCoordinator::_isPristineReplicaset(OperationContext* opCtx,
                                                RemoteCommandTargeter& targeter) const {
    return topology_change_helpers::getDBNamesListFromReplicaSet(
               opCtx, targeter, _getExecutorForRemoteCommand())
        .empty();
}

RemoteCommandTargeter& AddShardCoordinator::_getTargeter(OperationContext* opCtx) {
    if (!_shardConnection) {
        const auto shardRegistry = Grid::get(opCtx)->shardRegistry();
        _shardConnection = shardRegistry->createConnection(_doc.getConnectionString());
    }

    return *(_shardConnection->getTargeter());
}

bool AddShardCoordinator::_hasShardingDataOnReplicaSet(OperationContext* opCtx) {
    auto& targeter = _getTargeter(opCtx);
    BSONObj existingShardIdentity;
    auto fetcherStatus =
        Status(ErrorCodes::InternalError, "Internal error running cursor callback in command");
    auto fetcher = topology_change_helpers::createFindFetcher(
        opCtx,
        targeter,
        NamespaceString::kServerConfigurationNamespace,
        BSON("_id" << ShardIdentityType::IdName),
        repl::ReadConcernLevel::kMajorityReadConcern,
        [&](const std::vector<BSONObj>& docs) -> bool {
            const auto numDocs = docs.size();
            tassert(10556000,
                    "Found more than one shardIdentity document on the replica set being added",
                    numDocs <= 1);
            if (numDocs == 1) {
                existingShardIdentity = docs[0];
            }
            return false;
        },
        [&](const Status& status) { fetcherStatus = status; },
        _getExecutorForRemoteCommand());
    uassertStatusOK(fetcher->schedule());
    uassertStatusOK(fetcher->join(opCtx));
    uassertStatusOK(fetcherStatus);

    if (!existingShardIdentity.isEmpty()) {
        return true;
    }

    for (const auto& nss :
         std::vector<NamespaceString>{NamespaceString::kConfigShardCatalogDatabasesNamespace,
                                      NamespaceString::kConfigShardCatalogCollectionsNamespace,
                                      NamespaceString::kConfigShardCatalogChunksNamespace,
                                      NamespaceString::kVectorClockNamespace,
                                      NamespaceString::kConfigDatabasesNamespace,
                                      NamespaceString::kConfigsvrChunksNamespace,
                                      NamespaceString::kConfigsvrCollectionsNamespace,
                                      NamespaceString::kConfigsvrPlacementHistoryNamespace,
                                      NamespaceString::kConfigsvrTagsNamespace,
                                      NamespaceString::kConfigVersionNamespace,
                                      NamespaceString::kConfigMongosNamespace,
                                      NamespaceString::kConfigsvrShardsNamespace}) {
        auto fetcherStatus =
            Status(ErrorCodes::InternalError, "Internal error running cursor callback in command");
        bool hasDocument = false;
        auto fetcher = topology_change_helpers::createFindFetcher(
            opCtx,
            targeter,
            nss,
            /*filter=*/BSONObj(),
            repl::ReadConcernLevel::kMajorityReadConcern,
            [&](const std::vector<BSONObj>& docs) -> bool {
                if (!docs.empty()) {
                    hasDocument = true;
                }
                return true;
            },
            [&](const Status& status) { fetcherStatus = status; },
            _getExecutorForRemoteCommand());
        uassertStatusOK(fetcher->schedule());
        uassertStatusOK(fetcher->join(opCtx));
        uassertStatusOK(fetcherStatus);
        if (hasDocument) {
            return true;
        }
    }

    return false;
}

Status AddShardCoordinator::_runWithRetries(std::function<void()>&& function,
                                            std::shared_ptr<executor::ScopedTaskExecutor> executor,
                                            const CancellationToken& token) {
    size_t failCounter = 0;

    const auto retVal = AsyncTry([&]() {
                            try {
                                function();
                            } catch (const DBException& ex) {
                                return ex.toStatus();
                            }
                            return Status::OK();
                        })
                            .until([&](const Status& status) {
                                if (status.isOK()) {
                                    return true;
                                }
                                if (!_isRetriableErrorForDDLCoordinator(status)) {
                                    return true;
                                }
                                failCounter++;
                                if (failCounter >= kMaxFailedRetryCount) {
                                    return true;
                                }
                                return false;
                            })
                            .withBackoffBetweenIterations(kExponentialBackoff)
                            .on(**executor, token)
                            .getNoThrow();

    if (retVal != Status::OK()) {
        _giveUpTrying = true;
    }

    return retVal;
}

boost::optional<std::function<OperationSessionInfo(OperationContext*)>>
AddShardCoordinator::_osiGenerator() {
    return boost::make_optional<std::function<OperationSessionInfo(OperationContext*)>>(
        [this](OperationContext* opCtx) -> OperationSessionInfo { return getNewSession(opCtx); });
}

void AddShardCoordinator::_standardizeClusterParameters(OperationContext* opCtx) {
    ConfigsvrCoordinatorService::getService(opCtx)->waitForAllOngoingCoordinatorsOfType(
        opCtx, ConfigsvrCoordinatorTypeEnum::kSetClusterParameter);

    auto configSvrClusterParameterDocs =
        topology_change_helpers::getClusterParametersLocally(opCtx);

    // If this is the first shard being added, and no cluster parameters have been set, then this
    // can be seen as a replica set to shard conversion - absorb all of this shard's cluster
    // parameters. Otherwise, push our cluster parameters to the shard.
    if (_isFirstShard(opCtx)) {
        bool clusterParameterDocsEmpty = std::all_of(
            configSvrClusterParameterDocs.begin(),
            configSvrClusterParameterDocs.end(),
            [&](const std::pair<boost::optional<TenantId>, std::vector<BSONObj>>& tenantParams) {
                return tenantParams.second.empty();
            });
        if (clusterParameterDocsEmpty) {
            auto parameters = topology_change_helpers::getClusterParametersFromReplicaSet(
                opCtx, _getTargeter(opCtx), _getExecutorForRemoteCommand());
            topology_change_helpers::setClusterParametersLocally(opCtx, parameters);
            return;
        }
    }
    topology_change_helpers::setClusterParametersOnReplicaSet(opCtx,
                                                              _getTargeter(opCtx),
                                                              configSvrClusterParameterDocs,
                                                              _osiGenerator(),
                                                              _getExecutorForRemoteCommand());
}

bool AddShardCoordinator::_isFirstShard(OperationContext* opCtx) {
    auto shardRegistry = Grid::get(opCtx)->shardRegistry();
    shardRegistry->reload(opCtx);
    return shardRegistry->getNumShards(opCtx) == 0;
}

mongo::ServerGlobalParams::FCVSnapshot::FCV AddShardCoordinator::_getFCVOnReplicaSet(
    OperationContext* opCtx) {
    BSONObj fcvDoc;
    auto& targeter = _getTargeter(opCtx);
    auto fetcherStatus =
        Status(ErrorCodes::InternalError, "Internal error running cursor callback in command");
    auto fetcher = topology_change_helpers::createFindFetcher(
        opCtx,
        targeter,
        NamespaceString::kServerConfigurationNamespace,
        BSON("_id" << multiversion::kParameterName),
        repl::ReadConcernLevel::kMajorityReadConcern,
        [&](const std::vector<BSONObj>& docs) -> bool {
            const auto numDocs = docs.size();
            tassert(10947401,
                    "Didn't find a FCV document on the replica set being added",
                    numDocs == 1);
            fcvDoc = docs[0];
            return false;
        },
        [&](const Status& status) { fetcherStatus = status; },
        _getExecutorForRemoteCommand());
    uassertStatusOK(fetcher->schedule());
    uassertStatusOK(fetcher->join(opCtx));
    uassertStatusOK(fetcherStatus);
    return uassertStatusOK(FeatureCompatibilityVersionParser::parse(fcvDoc));
}

void AddShardCoordinator::_setFCVOnReplicaSet(OperationContext* opCtx,
                                              mongo::ServerGlobalParams::FCVSnapshot::FCV fcv,
                                              bool isWriteBlockedNewReplicaSet) {
    if (_doc.getIsConfigShard()) {
        return;
    }
    auto const sessionInfo = getNewSession(opCtx);

    // (Generic FCV reference): This FCV reference should exist across LTS binary versions.
    if (multiversion::GenericFCV::kLastLTS != multiversion::GenericFCV::kLastContinuous &&
        fcv == multiversion::GenericFCV::kLastContinuous && !isWriteBlockedNewReplicaSet &&
        disableTransitionFromLastLTSToLastContinuousWithUserData.load()) {
        // setFCV has an upgrade path from lastLTS to lastContinuous, which is purpose-built for
        // adding new, empty shards to an existing sharded cluster. It must not be used during
        // promotion of a replica set to a sharded cluster, as it is not tested with user data,
        // and doesn't allow roll back if the upgrade fails (see SERVER-107829, SERVER-109474).
        auto originalFcv = _getFCVOnReplicaSet(opCtx);
        // (Generic FCV reference): This FCV reference should exist across LTS binary versions.
        uassert(ErrorCodes::IllegalOperation,
                fmt::format("Can't add shard '{}' because it is not empty and it has FCV '{}', "
                            "and the config server doesn't support upgrading its FCV to '{}'. ",
                            _doc.getConnectionString().toString(),
                            multiversion::toString(originalFcv),
                            multiversion::toString(fcv)),
                originalFcv != multiversion::GenericFCV::kLastLTS);
    }

    SetFeatureCompatibilityVersion setFcvCmd(fcv);
    setFcvCmd.setDbName(DatabaseName::kAdmin);
    setFcvCmd.setFromConfigServer(true);
    generic_argument_util::setMajorityWriteConcern(setFcvCmd);

    uassertStatusOK(topology_change_helpers::runCommandForAddShard(opCtx,
                                                                   _getTargeter(opCtx),
                                                                   DatabaseName::kAdmin,
                                                                   setFcvCmd.toBSON(),
                                                                   _getExecutorForRemoteCommand())
                        .commandStatus);
}

void AddShardCoordinator::_blockUserWrites(OperationContext* opCtx) {
    auto level = _doc.getOriginalUserWriteBlockingLevel();
    if (!level.has_value()) {
        level = _getUserWritesBlockFromReplicaSet(opCtx);
        _doc.setOriginalUserWriteBlockingLevel(static_cast<int32_t>(*level));
        _updateStateDocument(opCtx, StateDoc(_doc));
    }
    topology_change_helpers::setUserWriteBlockingState(
        opCtx,
        _getTargeter(opCtx),
        topology_change_helpers::UserWriteBlockingLevel::All,
        true, /* block writes */
        _osiGenerator(),
        _getExecutorForRemoteCommand());
}

void AddShardCoordinator::_restoreUserWrites(OperationContext* opCtx) {
    uint8_t level = static_cast<uint8_t>(*_doc.getOriginalUserWriteBlockingLevel());
    if (level & topology_change_helpers::UserWriteBlockingLevel::Writes) {
        level |= topology_change_helpers::UserWriteBlockingLevel::DDLOperations;
    }
    topology_change_helpers::setUserWriteBlockingState(opCtx,
                                                       _getTargeter(opCtx),
                                                       level,
                                                       true, /* block writes */
                                                       _osiGenerator(),
                                                       _getExecutorForRemoteCommand());
}

void AddShardCoordinator::_blockFCVChangesOnReplicaSet(OperationContext* opCtx) {
    // The block does not synchronize with ongoing setFCV commands. This is okay
    // because the addShard operation will later send its own setFCV command in its execution,
    // which will serialize with any ongoing setFCV commands.
    BSONObjBuilder builder;
    builder.append("_id", kBlockFCVDocumentId);
    write_ops::InsertCommandRequest insertOp(NamespaceString::kBlockFCVChangesNamespace,
                                             {builder.obj()});
    insertOp.setWriteConcern(defaultMajorityWriteConcern());
    const auto sessionInfo = getNewSession(opCtx);
    generic_argument_util::setOperationSessionInfo(insertOp, sessionInfo);
    const auto commandResponse =
        topology_change_helpers::runCommandForAddShard(opCtx,
                                                       _getTargeter(opCtx),
                                                       DatabaseName::kConfig,
                                                       insertOp.toBSON(),
                                                       _getExecutorForRemoteCommand());
    Status status = getStatusFromWriteCommandReply(commandResponse.response);
    // In case of phase retrial, it is okay to swallow the duplicate key exception on the next try.
    if (!status.isOK() && status.code() != ErrorCodes::DuplicateKey) {
        uassertStatusOK(status);
    }
}

void AddShardCoordinator::_unblockFCVChangesOnNewShard(OperationContext* opCtx,
                                                       bool isAuthoritative) {
    // Drop the collection to clean up the namespace
    auto& targeter = _getTargeter(opCtx);
    const auto osi = (*_osiGenerator())(opCtx);
    ShardsvrDropCollectionParticipant dropCollectionParticipantCommand(
        NamespaceString::kBlockFCVChangesNamespace);
    dropCollectionParticipantCommand.setDropSystemCollections(true);
    dropCollectionParticipantCommand.setRequireCollectionEmpty(false);
    dropCollectionParticipantCommand.setForceLegacyRefresh(!isAuthoritative);
    generic_argument_util::setMajorityWriteConcern(dropCollectionParticipantCommand);
    generic_argument_util::setOperationSessionInfo(dropCollectionParticipantCommand, osi);
    const auto dropCmdResponse =
        topology_change_helpers::runCommandForAddShard(opCtx,
                                                       targeter,
                                                       DatabaseName::kConfig,
                                                       dropCollectionParticipantCommand.toBSON(),
                                                       _getExecutorForRemoteCommand());
    uassertStatusOK(getStatusFromWriteCommandReply(dropCmdResponse.response));
}

topology_change_helpers::UserWriteBlockingLevel
AddShardCoordinator::_getUserWritesBlockFromReplicaSet(OperationContext* opCtx) {
    auto& targeter = _getTargeter(opCtx);
    auto fetcherStatus =
        Status(ErrorCodes::InternalError, "Internal error running cursor callback in command");
    uint8_t level = topology_change_helpers::UserWriteBlockingLevel::None;

    // Retrieve the specific user write block level
    auto fetcher = topology_change_helpers::createFindFetcher(
        opCtx,
        targeter,
        NamespaceString::kUserWritesCriticalSectionsNamespace,
        /*filter=*/BSONObj(),
        repl::ReadConcernLevel::kMajorityReadConcern,
        [&](const std::vector<BSONObj>& docs) -> bool {
            for (const BSONObj& doc : docs) {
                const auto parsedDoc = UserWriteBlockingCriticalSectionDocument::parse(
                    doc, IDLParserContext("UserWriteBlockingCriticalSectionDocument"));
                if (parsedDoc.getBlockNewUserShardedDDL()) {
                    level |= topology_change_helpers::UserWriteBlockingLevel::DDLOperations;
                }

                if (parsedDoc.getBlockUserWrites()) {
                    level |= topology_change_helpers::UserWriteBlockingLevel::Writes;
                }
            }
            return true;
        },
        [&](const Status& status) { fetcherStatus = status; },
        _getExecutorForRemoteCommand());
    uassertStatusOK(fetcher->schedule());
    uassertStatusOK(fetcher->join(opCtx));
    uassertStatusOK(fetcherStatus);

    return topology_change_helpers::UserWriteBlockingLevel(level);
}

bool AddShardCoordinator::_tryBlockNewReplicaSet(OperationContext* opCtx,
                                                 RemoteCommandTargeter& targeter) {
    auto assertPristineReplicaSet = [&] {
        uassert(ErrorCodes::IllegalOperation,
                fmt::format("can't add shard '{}' because it's not empty.",
                            _doc.getConnectionString().toString()),
                _isPristineReplicaset(opCtx, targeter));
    };

    // If converting to a config shard, treat this as a promotion and never block writes.
    if (_doc.getIsConfigShard()) {
        if (!_isFirstShard(opCtx)) {
            assertPristineReplicaSet();
        }
        return false;
    }

    // If it's not the first shard, we always expect the replicaset to be clean.
    if (!_isFirstShard(opCtx)) {
        _blockUserWrites(opCtx);
        assertPristineReplicaSet();
        return true;
    }

    // For the first shard, we have two scenarios:
    // (1) adding an empty shard when initializing a new sharded cluster
    // (2) promoting a replica set, possibly containing user data, to a sharded cluster
    // If we're adding a first empty shard, block user writes:
    // This allows us to safely upgrade the FCV, is only supported for empty shards in some cases.
    if (_isPristineReplicaset(opCtx, targeter)) {
        _blockUserWrites(opCtx);
        if (_isPristineReplicaset(opCtx, targeter)) {
            return true;
        }
    }

    if (_doc.getOriginalUserWriteBlockingLevel().has_value()) {
        // We raced with the first user write. Undo the write block and continue as a promotion.
        _restoreUserWrites(opCtx);
    }

    return false;
}

void AddShardCoordinator::_dropSessionsCollection(OperationContext* opCtx) {
    ListCollections listCollectionsCmd;
    listCollectionsCmd.setDbName(DatabaseName::kConfig);
    listCollectionsCmd.setFilter(BSON("name" << NamespaceString::kLogicalSessionsNamespace.coll()));

    auto res = topology_change_helpers::runCommandForAddShard(opCtx,
                                                              _getTargeter(opCtx),
                                                              DatabaseName::kConfig,
                                                              listCollectionsCmd.toBSON(),
                                                              _getExecutorForRemoteCommand());
    uassertStatusOK(res.commandStatus);

    auto parsedResponse =
        ListCollectionsReply::parse(res.response, IDLParserContext("ListCollectionReply"));
    tassert(10235201,
            "Found more than one system.session collection on the replica set being added",
            parsedResponse.getCursor().getFirstBatch().size() <= 1);
    if (parsedResponse.getCursor().getFirstBatch().size() == 0) {
        return;
    }

    auto uuid = parsedResponse.getCursor().getFirstBatch()[0].getInfo()->getUuid();

    BSONObjBuilder builder;
    builder.append("drop", NamespaceString::kLogicalSessionsNamespace.coll());
    uuid->appendToBuilder(&builder, "collectionUUID");
    {
        BSONObjBuilder wcBuilder(builder.subobjStart("writeConcern"));
        wcBuilder.append("w", "majority");
    }

    uassertStatusOK(topology_change_helpers::runCommandForAddShard(
                        opCtx,
                        _getTargeter(opCtx),
                        NamespaceString::kLogicalSessionsNamespace.dbName(),
                        builder.done(),
                        _getExecutorForRemoteCommand())
                        .commandStatus);
}

void AddShardCoordinator::_drainOngoingDDLOperations(OperationContext* opCtx) {
    ShardsvrDrainOngoingDDLOperations cmd;
    cmd.setDbName(DatabaseName::kAdmin);
    auto res = topology_change_helpers::runCommandForAddShard(opCtx,
                                                              _getTargeter(opCtx),
                                                              DatabaseName::kAdmin,
                                                              cmd.toBSON(),
                                                              _getExecutorForRemoteCommand());
    uassertStatusOK(res.commandStatus);
}

}  // namespace mongo
