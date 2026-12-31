// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/s/migration_destination_manager.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/client/read_preference.h"
#include "mongo/db/auth/authorization_manager.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/cancelable_operation_context.h"
#include "mongo/db/client.h"
#include "mongo/db/database_name_util.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/generic_argument_util.h"
#include "mongo/db/global_catalog/ddl/sharding_recovery_service.h"
#include "mongo/db/global_catalog/shard_key_pattern.h"
#include "mongo/db/global_catalog/sharding_catalog_client.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/global_catalog/type_shard.h"
#include "mongo/db/index/index_constants.h"
#include "mongo/db/index_builds/index_builds_coordinator.h"
#include "mongo/db/keypattern.h"
#include "mongo/db/logical_time.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/persistent_task_store.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/internal_plans.h"
#include "mongo/db/query/write_ops/delete.h"
#include "mongo/db/query/write_ops/update_result.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/repl/read_concern_level.h"
#include "mongo/db/repl/repl_client_info.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/router_role/cluster_commands_helpers.h"
#include "mongo/db/s/migration_batch_fetcher.h"
#include "mongo/db/s/migration_util.h"
#include "mongo/db/s/move_timing_helper.h"
#include "mongo/db/s/primary_only_service_helpers/primary_only_service_retry_strategy.h"
#include "mongo/db/s/primary_only_service_helpers/with_automatic_retry.h"
#include "mongo/db/s/range_deletion_task_gen.h"
#include "mongo/db/s/range_deletion_util.h"
#include "mongo/db/s/start_chunk_clone_request.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context.h"
#include "mongo/db/session/session_catalog.h"
#include "mongo/db/session/session_catalog_mongod.h"
#include "mongo/db/shard_role/ddl/list_collections_gen.h"
#include "mongo/db/shard_role/ddl/list_indexes_allowed_fields.h"
#include "mongo/db/shard_role/ddl/list_indexes_gen.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/collection_metadata.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/shard_catalog/collection_sharding_runtime.h"
#include "mongo/db/shard_role/shard_catalog/database.h"
#include "mongo/db/shard_role/shard_catalog/document_validation.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/db/shard_role/shard_catalog/list_indexes.h"
#include "mongo/db/shard_role/shard_catalog/operation_sharding_state.h"
#include "mongo/db/shard_role/shard_catalog/shard_filtering_metadata_refresh.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/sharding_environment/client/shard.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/db/sharding_environment/sharding_feature_flags_gen.h"
#include "mongo/db/sharding_environment/sharding_runtime_d_params_gen.h"
#include "mongo/db/sharding_environment/sharding_statistics.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/topology/shard_registry.h"
#include "mongo/db/topology/sharding_state.h"
#include "mongo/db/topology/user_write_block/replica_set_write_block_bypass.h"
#include "mongo/db/topology/user_write_block/replica_set_write_block_state.h"
#include "mongo/db/topology/user_write_block/user_write_block_bypass.h"
#include "mongo/db/topology/vector_clock/vector_clock.h"
#include "mongo/db/transaction/transaction_participant.h"
#include "mongo/db/write_concern.h"
#include "mongo/executor/task_executor_pool.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/compiler.h"
#include "mongo/rpc/get_status_from_command_result.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/debug_util.h"
#include "mongo/util/decorable.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/out_of_line_executor.h"
#include "mongo/util/producer_consumer_queue.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"

#include <array>
#include <mutex>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
// IWYU pragma: no_include "cxxabi.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kShardingMigration

namespace mongo {
namespace {

MONGO_FAIL_POINT_DEFINE(hangMigrationRecipientBeforeWaitingNoIndexBuildInProgress);

const auto getMigrationDestinationManager =
    ServiceContext::declareDecoration<MigrationDestinationManager>();

const WriteConcernOptions kMajorityWriteConcern(WriteConcernOptions::kMajority,
                                                // Note: Even though we're setting UNSET here,
                                                // kMajority implies JOURNAL if journaling is
                                                // supported by mongod and
                                                // writeConcernMajorityJournalDefault is set to true
                                                // in the ReplSetConfig.
                                                WriteConcernOptions::SyncMode::UNSET,
                                                WriteConcernOptions::kNoWaiting);

void checkOutSessionAndVerifyTxnState(OperationContext* opCtx) {
    auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx);
    mongoDSessionCatalog->checkOutUnscopedSession(opCtx);
    TransactionParticipant::get(opCtx).beginOrContinue(
        opCtx,
        {*opCtx->getTxnNumber()},
        /*autocommit=*/boost::none,
        TransactionParticipant::TransactionActions::kNone);
}

template <typename Callable>
constexpr bool returnsVoid() {
    return std::is_void_v<std::invoke_result_t<Callable>>;
}

// Yields the checked out session before running the given function. If the function runs without
// throwing, will reacquire the session and verify it is still valid to proceed with the migration.
template <typename Callable, std::enable_if_t<!returnsVoid<Callable>(), int> = 0>
auto runWithoutSession(OperationContext* opCtx, Callable&& callable) {
    auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx);
    mongoDSessionCatalog->checkInUnscopedSession(opCtx,
                                                 OperationContextSession::CheckInReason::kYield);

    auto retVal = callable();

    // The below code can throw, so it cannot run in a scope guard.
    opCtx->checkForInterrupt();
    checkOutSessionAndVerifyTxnState(opCtx);

    return retVal;
}

// Same as runWithoutSession above but takes a void function.
template <typename Callable, std::enable_if_t<returnsVoid<Callable>(), int> = 0>
void runWithoutSession(OperationContext* opCtx, Callable&& callable) {
    auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx);
    mongoDSessionCatalog->checkInUnscopedSession(opCtx,
                                                 OperationContextSession::CheckInReason::kYield);

    callable();

    // The below code can throw, so it cannot run in a scope guard.
    opCtx->checkForInterrupt();
    checkOutSessionAndVerifyTxnState(opCtx);
}

/**
 * Returns a human-readabale name of the migration manager's state.
 */
std::string stateToString(MigrationDestinationManager::State state) {
    switch (state) {
        case MigrationDestinationManager::kReady:
            return "ready";
        case MigrationDestinationManager::kClone:
            return "clone";
        case MigrationDestinationManager::kCatchup:
            return "catchup";
        case MigrationDestinationManager::kSteady:
            return "steady";
        case MigrationDestinationManager::kCommitStart:
            return "commitStart";
        case MigrationDestinationManager::kEnteredCritSec:
            return "enteredCriticalSection";
        case MigrationDestinationManager::kExitCritSec:
            return "exitCriticalSection";
        case MigrationDestinationManager::kDone:
            return "done";
        case MigrationDestinationManager::kFail:
            return "fail";
        case MigrationDestinationManager::kAbort:
            return "abort";
        default:
            MONGO_UNREACHABLE_TASSERT(10083523);
    }
}

/**
 * Checks if an upsert of a remote document will override a local document with the same _id but in
 * a different range on this shard. Must be in WriteContext to avoid races and DBHelper errors.
 *
 * TODO SERVER-123300: Could optimize this check out if sharding on _id.
 */
bool willOverrideLocalId(OperationContext* opCtx,
                         const NamespaceString& nss,
                         BSONObj min,
                         BSONObj max,
                         BSONObj shardKeyPattern,
                         BSONObj remoteDoc,
                         BSONObj* localDoc) {
    *localDoc = BSONObj();
    if (Helpers::findById(opCtx, nss, remoteDoc, *localDoc)) {
        return !isDocumentKeyInRange(*localDoc, min, max, shardKeyPattern);
    }

    return false;
}

/**
 * Returns true if the majority of the nodes and the nodes corresponding to the given writeConcern
 * (if not empty) have applied till the specified lastOp.
 */
bool opReplicatedEnough(OperationContext* opCtx,
                        const repl::OpTime& lastOpApplied,
                        const WriteConcernOptions& writeConcern) {
    WriteConcernResult writeConcernResult;
    writeConcernResult.wTimedOut = false;

    Status majorityStatus =
        waitForWriteConcern(opCtx, lastOpApplied, kMajorityWriteConcern, &writeConcernResult);
    if (!majorityStatus.isOK()) {
        if (!writeConcernResult.wTimedOut) {
            uassertStatusOK(majorityStatus);
        }
        return false;
    }

    // Enforce the user specified write concern after "majority" so it covers the union of the 2
    // write concerns in case the user's write concern is stronger than majority
    WriteConcernOptions userWriteConcern(writeConcern);
    userWriteConcern.wTimeout = WriteConcernOptions::kNoWaiting;
    writeConcernResult.wTimedOut = false;

    Status userStatus =
        waitForWriteConcern(opCtx, lastOpApplied, userWriteConcern, &writeConcernResult);
    if (!userStatus.isOK()) {
        if (!writeConcernResult.wTimedOut) {
            uassertStatusOK(userStatus);
        }
        return false;
    }
    return true;
}

/**
 * Create the migration clone request BSON object to send to the source shard.
 *
 * 'sessionId' unique identifier for this migration.
 */
BSONObj createMigrateCloneRequest(const NamespaceString& nss, const MigrationSessionId& sessionId) {
    BSONObjBuilder builder;
    builder.append("_migrateClone",
                   NamespaceStringUtil::serialize(nss, SerializationContext::stateDefault()));
    sessionId.append(&builder);
    return builder.obj();
}

/**
 * Create the migration transfer mods request BSON object to send to the source shard.
 *
 * 'sessionId' unique identifier for this migration.
 */
BSONObj createTransferModsRequest(const NamespaceString& nss, const MigrationSessionId& sessionId) {
    BSONObjBuilder builder;
    builder.append("_transferMods",
                   NamespaceStringUtil::serialize(nss, SerializationContext::stateDefault()));
    sessionId.append(&builder);
    return builder.obj();
}

BSONObj criticalSectionReason(const MigrationSessionId& sessionId) {
    BSONObjBuilder builder;
    builder.append("recvChunk", 1);
    sessionId.append(&builder);
    return builder.obj();
}

bool migrationRecipientRecoveryDocumentExists(OperationContext* opCtx,
                                              const MigrationSessionId& sessionId) {
    PersistentTaskStore<MigrationRecipientRecoveryDocument> store(
        NamespaceString::kMigrationRecipientsNamespace);

    return store.count(opCtx,
                       BSON(MigrationRecipientRecoveryDocument::kMigrationSessionIdFieldName
                            << sessionId.toString())) > 0;
}

bool isFirstMigration(OperationContext* opCtx, const NamespaceString& nss) {
    const auto scopedCsr = CollectionShardingRuntime::acquireShared(opCtx, nss);
    if (scopedCsr->isUnowned()) {
        return true;
    }
    if (const auto optMetadata = scopedCsr->getCurrentMetadataIfKnown()) {
        const auto& metadata = *optMetadata;
        return metadata.hasRoutingTable() && !metadata.currentShardHasAnyChunks();
    }
    return true;
}

// Throws if this configShard is currently draining.
void checkConfigShardIsNotDraining(OperationContext* opCtx) {
    DBDirectClient dbClient(opCtx);
    const auto thisShardId = ShardingState::get(opCtx)->shardId();
    const auto doc = dbClient.findOne(NamespaceString::kConfigsvrShardsNamespace,
                                      BSON(ShardType::name << thisShardId));
    uassert(ErrorCodes::ShardNotFound, "Shard has been removed", !doc.isEmpty());

    const auto shardDoc = uassertStatusOK(ShardType::fromBSON(doc));
    uassert(ErrorCodes::ShardNotFound, "Shard is currently draining", !shardDoc.getDraining());
}

// Enabling / disabling these fail points pauses / resumes MigrateStatus::_go(), the thread which
// receives a chunk migration from the donor.
MONGO_FAIL_POINT_DEFINE(migrateThreadHangAtStep1);
MONGO_FAIL_POINT_DEFINE(migrateThreadHangAtStep2);
MONGO_FAIL_POINT_DEFINE(migrateThreadHangAtStep3);
MONGO_FAIL_POINT_DEFINE(migrateThreadHangAtStep4);
MONGO_FAIL_POINT_DEFINE(migrateThreadHangAtStep5);
MONGO_FAIL_POINT_DEFINE(migrateThreadHangAtStep6);
MONGO_FAIL_POINT_DEFINE(migrateThreadHangAfterSteadyTransition);
MONGO_FAIL_POINT_DEFINE(migrateThreadHangAtStep7);
MONGO_FAIL_POINT_DEFINE(migrateThreadHangAfterTransferModsOverrideCheck);

MONGO_FAIL_POINT_DEFINE(failMigrationOnRecipient);
MONGO_FAIL_POINT_DEFINE(failMigrationReceivedOutOfRangeOperation);
MONGO_FAIL_POINT_DEFINE(migrationRecipientFailPostCommitRefresh);
MONGO_FAIL_POINT_DEFINE(hangMigrationRecipientAfterPersistingRecoveryDoc);

}  // namespace

const ReplicaSetAwareServiceRegistry::Registerer<MigrationDestinationManager> mdmRegistry(
    "MigrationDestinationManager", {"ShardingInitializationMongoDRegistry"});

MigrationDestinationManager::MigrationDestinationManager() = default;

MigrationDestinationManager::~MigrationDestinationManager() {
    if (_sessionMigration && _sessionMigration->joinable()) {
        _sessionMigration->join();
    }
    if (_migrateThreadHandle.joinable()) {
        _migrateThreadHandle.join();
    }
}

MigrationDestinationManager* MigrationDestinationManager::get(ServiceContext* serviceContext) {
    return &getMigrationDestinationManager(serviceContext);
}

MigrationDestinationManager* MigrationDestinationManager::get(OperationContext* opCtx) {
    return &getMigrationDestinationManager(opCtx->getServiceContext());
}

MigrationDestinationManager::State MigrationDestinationManager::getState() const {
    std::lock_guard<std::mutex> sl(_mutex);
    return _state;
}

void MigrationDestinationManager::_setState(State newState) {
    std::lock_guard<std::mutex> sl(_mutex);
    _state = newState;
    _stateChangedCV.notify_all();
}

void MigrationDestinationManager::_setStateFailNoLog(std::string_view msg) {
    {
        std::lock_guard<std::mutex> sl(_mutex);
        _errmsg = std::string{msg};
        _state = kFail;
        _stateChangedCV.notify_all();
    }

    if (_sessionMigration) {
        _sessionMigration->forceFail(msg);
    }
}

void MigrationDestinationManager::_setStateFail(std::string_view msg) {
    static StaticImmortal<logv2::SeveritySuppressor> logSuppressor{
        Seconds{1}, logv2::LogSeverity::Log(), logv2::LogSeverity::Debug(2)};
    LOGV2_DEBUG(21998,
                (*logSuppressor)().toInt(),
                "Error during migration",
                "error"_attr = redact(msg),
                "migrationId"_attr = _migrationId);
    _setStateFailNoLog(msg);
}

void MigrationDestinationManager::_setStateFailWarn(std::string_view msg) {
    static StaticImmortal<logv2::SeveritySuppressor> logSuppressor{
        Seconds{1}, logv2::LogSeverity::Warning(), logv2::LogSeverity::Debug(2)};
    LOGV2_DEBUG(22010,
                (*logSuppressor)().toInt(),
                "Error during migration",
                "error"_attr = redact(msg),
                "migrationId"_attr = _migrationId);
    _setStateFailNoLog(msg);
}

bool MigrationDestinationManager::isActive() const {
    std::lock_guard<std::mutex> lk(_mutex);
    return _isActive(lk);
}

bool MigrationDestinationManager::isActiveOn(const NamespaceString& nss) const {
    std::lock_guard<std::mutex> lk(_mutex);
    return _isActive(lk) && _nss == nss;
}

bool MigrationDestinationManager::_isActive(WithLock) const {
    return _sessionId.has_value();
}

void MigrationDestinationManager::report(BSONObjBuilder& b,
                                         OperationContext* opCtx,
                                         bool waitForSteadyOrDone) {
    if (waitForSteadyOrDone) {
        std::unique_lock<std::mutex> lock(_mutex);
        try {
            opCtx->waitForConditionOrInterruptFor(_stateChangedCV, lock, Seconds(1), [&]() -> bool {
                return _state != kReady && _state != kClone && _state != kCatchup;
            });
        } catch (...) {
            // Ignoring this error because this is an optional parameter and we catch timeout
            // exceptions later.
        }
        b.append("waited", true);
    }
    std::lock_guard<std::mutex> sl(_mutex);

    b.appendBool("active", _sessionId.has_value());

    if (_sessionId) {
        b.append("sessionId", _sessionId->toString());
    }

    b.append("ns", NamespaceStringUtil::serialize(_nss, SerializationContext::stateDefault()));
    b.append("from", _fromShardConnString.toString());
    b.append("fromShardId", _fromShard.toString());
    b.append("min", _min);
    b.append("max", _max);
    b.append("shardKeyPattern", _shardKeyPattern);
    b.append(StartChunkCloneRequest::kSupportsCriticalSectionDuringCatchUp, true);

    b.append("state", stateToString(_state));

    if (_state == kFail) {
        invariant(!_errmsg.empty());
        b.append("errmsg", _errmsg);
    }

    BSONObjBuilder bb(b.subobjStart("counts"));
    bb.append("cloned", _getNumCloned());
    bb.append("clonedBytes", _getNumBytesCloned());
    bb.append("catchup", _numCatchup);
    bb.append("steady", _numSteady);
    bb.done();
}

BSONObj MigrationDestinationManager::getMigrationStatusReport(
    const CollectionShardingRuntime::ScopedSharedCollectionShardingRuntime& scopedCsrLock) {
    std::lock_guard<std::mutex> lk(_mutex);
    if (_isActive(lk)) {
        boost::optional<long long> sessionOplogEntriesMigrated;
        if (_sessionMigration) {
            sessionOplogEntriesMigrated = _sessionMigration->getSessionOplogEntriesMigrated();
        }

        return migrationutil::makeMigrationStatusDocumentDestination(
            _nss, _fromShard, _toShard, false, _min, _max, sessionOplogEntriesMigrated);
    } else {
        return BSONObj();
    }
}

Status MigrationDestinationManager::start(OperationContext* opCtx,
                                          const NamespaceString& nss,
                                          ScopedReceiveChunk scopedReceiveChunk,
                                          const StartChunkCloneRequest& cloneRequest,
                                          const WriteConcernOptions& writeConcern) {
    // Reject the operation if the replica set write block is enabled.
    ReplicaSetWriteBlockState::get(opCtx)->checkIfIncomingMigrationAllowedToStart(opCtx);

    boost::optional<UUID> migrationId;
    stdx::thread migrateThreadHandle;
    std::unique_ptr<SessionCatalogMigrationDestination> sessionMigration;
    {
        std::lock_guard lk(_mutex);
        migrationId = _migrationId;
        migrateThreadHandle = std::exchange(_migrateThreadHandle, {});
        sessionMigration = std::exchange(_sessionMigration, nullptr);
    }

    // Wait for the session migration thread and the migrate thread to finish. Do not hold the
    // _mutex while waiting since it could lead to deadlock. It is safe to join _sessionMigration
    // and _migrateThreadHandle without holding the _mutex since they are only (re)set in start()
    // and restoreRecoveredMigrationState() and both of them require a ScopedReceiveChunk which
    // guarantees that there can only be one start() and restoreRecoveredMigrationState() call at
    // any given time.
    if (sessionMigration && sessionMigration->joinable()) {
        LOGV2_DEBUG(8991402,
                    2,
                    "Start waiting for the session migration thread for the previous migration to "
                    "complete before starting a new migration",
                    "previousMigrationSessionId"_attr = sessionMigration->getMigrationSessionId(),
                    "currentMigrationSessionId"_attr = cloneRequest.getSessionId(),
                    "previousMigrationId"_attr = migrationId,
                    "currentMigrationId"_attr = cloneRequest.getMigrationId());
        sessionMigration->join();
        LOGV2_DEBUG(8991403,
                    2,
                    "Finished waiting for the session migration thread for the previous migration "
                    "to complete before starting a new migration",
                    "previousMigrationId"_attr = migrationId,
                    "currentMigrationId"_attr = cloneRequest.getMigrationId());
    }

    if (migrateThreadHandle.joinable()) {
        LOGV2_DEBUG(8991404,
                    2,
                    "Start waiting for the migrate thread for the previous migration to "
                    "complete before starting a new migration",
                    "previousMigrationId"_attr = migrationId,
                    "currentMigrationId"_attr = cloneRequest.getMigrationId());
        migrateThreadHandle.join();
        LOGV2_DEBUG(8991405,
                    2,
                    "Finished waiting for the migrate thread for the previous migration to "
                    "complete before starting a new migration",
                    "previousMigrationId"_attr = migrationId,
                    "currentMigrationId"_attr = cloneRequest.getMigrationId());
    }

    std::lock_guard<std::mutex> lk(_mutex);
    invariant(!_sessionId);
    invariant(!_scopedReceiveChunk);

    _state = kReady;
    _stateChangedCV.notify_all();
    _errmsg = "";

    _migrationId = cloneRequest.getMigrationId();
    _lsid = cloneRequest.getLsid();
    _txnNumber = cloneRequest.getTxnNumber();

    _nss = nss;
    _fromShard = cloneRequest.getFromShardId();
    _fromShardConnString =
        uassertStatusOK(Grid::get(opCtx)->shardRegistry()->getShard(opCtx, _fromShard))
            ->getConnString();
    _toShard = cloneRequest.getToShardId();
    _min = cloneRequest.getMinKey();
    _max = cloneRequest.getMaxKey();
    _enclosingChunk = cloneRequest.getEnclosingChunk();
    _isAuthoritative = cloneRequest.isAuthoritative();
    _shardKeyPattern = cloneRequest.getShardKeyPattern();

    _writeConcern = writeConcern;

    _chunkMarkedPending = false;

    _migrationCloningProgress = std::make_shared<MigrationCloningProgressSharedState>();

    _numCatchup = 0;
    _numSteady = 0;

    _sessionId = cloneRequest.getSessionId();
    _scopedReceiveChunk = std::move(scopedReceiveChunk);

    invariant(!_canReleaseCriticalSectionPromise);
    _canReleaseCriticalSectionPromise = std::make_unique<SharedPromise<bool>>();

    invariant(!_migrateThreadFinishedPromise);
    _migrateThreadFinishedPromise = std::make_unique<SharedPromise<State>>();

    // Reset the cancellationSource at the start of every migration to avoid accumulating memory.
    auto newCancellationSource = CancellationSource();
    std::swap(_cancellationSource, newCancellationSource);

    _sessionMigration = std::make_unique<SessionCatalogMigrationDestination>(
        _nss, _fromShard, *_sessionId, *_migrationId, _cancellationSource.token());
    ShardingStatistics::get(opCtx).countRecipientMoveChunkStarted.addAndFetch(1);

    _migrateThreadHandle = stdx::thread([this, cancellationToken = _cancellationSource.token()]() {
        _migrateThread(cancellationToken);
    });

    return Status::OK();
}

Status MigrationDestinationManager::restoreRecoveredMigrationState(
    OperationContext* opCtx,
    ScopedReceiveChunk scopedReceiveChunk,
    const MigrationRecipientRecoveryDocument& recoveryDoc) {
    stdx::thread migrateThreadHandle;
    boost::optional<UUID> migrationId;
    {
        std::lock_guard lk(_mutex);
        migrationId = _migrationId;
        migrateThreadHandle = std::exchange(_migrateThreadHandle, {});
    }

    // Wait for the migrate thread to finish. Do not hold the _mutex while waiting since it could
    // lead to deadlock. It is safe to join _migrateThreadHandle without holding the _mutex since it
    // is only (re)set in start() and restoreRecoveredMigrationState() and both of them require a
    // ScopedReceiveChunk which guarantees that there can only be one start() and
    // restoreRecoveredMigrationState() call at any given time. It is not necessary to wait for
    // session migration thread since by design the recovery doc cannot exist if the session
    // migration has not finished.
    if (migrateThreadHandle.joinable()) {
        LOGV2_DEBUG(
            8991406,
            2,
            "Start waiting for the existing migrate thread to complete before recovering it",
            "migrationId"_attr = migrationId);
        migrateThreadHandle.join();
        LOGV2_DEBUG(
            8991407,
            2,
            "Finished waiting for the existing migrate thread to complete before recovering it",
            "migrationId"_attr = migrationId);
    }

    std::lock_guard<std::mutex> lk(_mutex);
    invariant(!_sessionId);

    _scopedReceiveChunk = std::move(scopedReceiveChunk);
    _nss = recoveryDoc.getNss();
    _migrationId = recoveryDoc.getId();
    _sessionId = recoveryDoc.getMigrationSessionId();
    _min = recoveryDoc.getRange().getMin();
    _max = recoveryDoc.getRange().getMax();
    _lsid = recoveryDoc.getLsid();
    _txnNumber = recoveryDoc.getTxnNumber();
    _clearShardCatalogCache = recoveryDoc.getClearShardCatalogCache();
    _state = kCommitStart;

    invariant(!_canReleaseCriticalSectionPromise);
    _canReleaseCriticalSectionPromise = std::make_unique<SharedPromise<bool>>();

    invariant(!_migrateThreadFinishedPromise);
    _migrateThreadFinishedPromise = std::make_unique<SharedPromise<State>>();

    LOGV2(6064500,
          "Recovering migration recipient",
          "migrationId"_attr = _migrationId,
          "sessionId"_attr = *_sessionId);

    _migrateThreadHandle = stdx::thread([this, cancellationToken = _cancellationSource.token()]() {
        _migrateThread(cancellationToken, /*skipToCritSecTaken=*/true);
    });

    return Status::OK();
}

repl::OpTime MigrationDestinationManager::fetchAndApplyBatch(
    OperationContext* opCtx,
    std::function<bool(OperationContext*, BSONObj)> applyBatchFn,
    std::function<bool(OperationContext*, BSONObj*)> fetchBatchFn) {

    SingleProducerSingleConsumerQueue<BSONObj>::Options options;
    options.maxQueueDepth = 1;

    SingleProducerSingleConsumerQueue<BSONObj> batches(options);
    repl::OpTime lastOpApplied;

    stdx::thread applicationThread{[&] {
        Client::initThread("batchApplier", opCtx->getService(), Client::noSession());
        auto executor =
            Grid::get(opCtx->getServiceContext())->getExecutorPool()->getFixedExecutor();
        auto applicationOpCtx = CancelableOperationContext(
            cc().makeOperationContext(), opCtx->getCancellationToken(), executor);

        // The operation must proceed even while replica set writes are blocked on
        // the recipient.
        ReplicaSetWriteBlockBypass::get(applicationOpCtx.get()).set(true);

        ScopeGuard consumerGuard([&] {
            batches.closeConsumerEnd();
            lastOpApplied =
                repl::ReplClientInfo::forClient(applicationOpCtx->getClient()).getLastOp();
        });

        try {
            while (true) {
                DisableDocumentValidation documentValidationDisabler(
                    applicationOpCtx.get(),
                    DocumentValidationSettings::kDisableSchemaValidationForInternalOp |
                        DocumentValidationSettings::kDisableInternalValidation);
                auto nextBatch = batches.pop(applicationOpCtx.get());
                if (!applyBatchFn(applicationOpCtx.get(), nextBatch)) {
                    return;
                }
            }
        } catch (...) {
            ClientLock lk(opCtx->getClient());
            opCtx->getServiceContext()->killOperation(lk, opCtx, ErrorCodes::Error(51008));
            LOGV2(21999, "Batch application failed", "error"_attr = redact(exceptionToStatus()));
        }
    }};


    {
        ScopeGuard applicationThreadJoinGuard([&] {
            batches.closeProducerEnd();
            applicationThread.join();
        });

        while (true) {
            BSONObj nextBatch;
            bool emptyBatch = fetchBatchFn(opCtx, &nextBatch);
            try {
                batches.push(nextBatch.getOwned(), opCtx);
                if (emptyBatch) {
                    break;
                }
            } catch (const ExceptionFor<ErrorCodes::ProducerConsumerQueueEndClosed>&) {
                break;
            }
        }
    }  // This scope ensures that the guard is destroyed

    // This check is necessary because the consumer thread uses killOp to propagate errors to the
    // producer thread (this thread)
    opCtx->checkForInterrupt();
    return lastOpApplied;
}

Status MigrationDestinationManager::abort(const MigrationSessionId& sessionId) {
    std::lock_guard<std::mutex> sl(_mutex);

    if (!_sessionId) {
        return Status::OK();
    }

    if (!_sessionId->matches(sessionId)) {
        return {ErrorCodes::CommandFailed,
                str::stream() << "received abort request from a stale session "
                              << sessionId.toString() << ". Current session is "
                              << _sessionId->toString()};
    }

    // Only cancel before kCommitStart. From kCommitStart onward, the thread may be inside
    // acquireRecoverableCriticalSectionBlockWrites, and interrupting it mid-flight leaves an
    // uncleared recovery document.
    if (_state < kCommitStart) {
        _cancellationSource.cancel();
    }

    _state = kAbort;
    _stateChangedCV.notify_all();
    _errmsg = "aborted";

    return Status::OK();
}

void MigrationDestinationManager::abortWithoutSessionIdCheck() {
    std::lock_guard<std::mutex> sl(_mutex);
    if (_state < kCommitStart) {
        _cancellationSource.cancel();
    }

    _state = kAbort;
    _stateChangedCV.notify_all();
    _errmsg = "aborted without session id check";
}

Status MigrationDestinationManager::startCommit(const MigrationSessionId& sessionId,
                                                bool clearShardCatalogCache) {
    std::unique_lock<std::mutex> lock(_mutex);

    const auto convergenceTimeout = Milliseconds(defaultConfigCommandTimeoutMS.load()) +
        Milliseconds(defaultConfigCommandTimeoutMS.load()) / 4;

    // The donor may have started the commit while the recipient is still busy processing
    // the last batch of mods sent in the catch up phase. Allow some time for synching up.
    auto deadline = Date_t::now() + convergenceTimeout;

    while (_state == kCatchup) {
        if (stdx::cv_status::timeout ==
            _stateChangedCV.wait_until(lock, deadline.toSystemTimePoint())) {
            return {ErrorCodes::CommandFailed,
                    str::stream() << "startCommit timed out waiting for the catch up completion. "
                                  << "Sender's session is " << sessionId.toString()
                                  << ". Current session is "
                                  << (_sessionId ? _sessionId->toString() : "none.")};
        }
    }

    if (_state != kSteady) {
        return {ErrorCodes::CommandFailed,
                str::stream() << "Migration startCommit attempted when not in STEADY state."
                              << " Sender's session is " << sessionId.toString()
                              << (_sessionId ? (". Current session is " + _sessionId->toString())
                                             : ". No active session on this shard.")};
    }

    // In STEADY state we must have active migration
    invariant(_sessionId);

    // This check guards against the (unusual) situation where the current donor shard has stalled,
    // during which the recipient shard crashed or timed out, and then began serving as a recipient
    // or donor for another migration.
    if (!_sessionId->matches(sessionId)) {
        return {ErrorCodes::CommandFailed,
                str::stream() << "startCommit received commit request from a stale session "
                              << sessionId.toString() << ". Current session is "
                              << _sessionId->toString()};
    }

    // Record the donor's instruction so the migrate thread uses it when entering the critical
    // section and persists it into the recipient recovery document.
    _clearShardCatalogCache = clearShardCatalogCache;

    _sessionMigration->finish();
    _state = kCommitStart;
    _stateChangedCV.notify_all();

    // Assigning a timeout slightly higher than the one used for network requests to the config
    // server. Enough time to retry at least once in case of network failures (SERVER-51397).
    deadline = Date_t::now() + convergenceTimeout;

    while (_state == kCommitStart) {
        if (stdx::cv_status::timeout ==
            _stateChangedCV.wait_until(lock, deadline.toSystemTimePoint())) {
            _errmsg = str::stream() << "startCommit timed out waiting, " << _sessionId->toString();
            _state = kFail;
            _stateChangedCV.notify_all();
            return {ErrorCodes::CommandFailed, _errmsg};
        }
    }
    if (_state != kEnteredCritSec) {
        return {ErrorCodes::CommandFailed,
                "startCommit failed, final data failed to transfer or failed to enter critical "
                "section"};
    }

    return Status::OK();
}

Status MigrationDestinationManager::exitCriticalSection(OperationContext* opCtx,
                                                        const MigrationSessionId& sessionId,
                                                        bool clearShardCatalogCache) {
    SharedSemiFuture<State> threadFinishedFuture;
    {
        std::unique_lock<std::mutex> lock(_mutex);
        if (!_sessionId || !_sessionId->matches(sessionId)) {
            LOGV2_DEBUG(5899104,
                        2,
                        "Request to exit recipient critical section does not match current session",
                        "migrationId"_attr = _migrationId,
                        "requested"_attr = sessionId,
                        "current"_attr = _sessionId);

            // No need to hold _mutex from here on. Release it because the lines below will acquire
            // other locks and holding the mutex could lead to deadlocks.
            lock.unlock();

            if (migrationRecipientRecoveryDocumentExists(opCtx, sessionId)) {
                // This node may have stepped down and interrupted the migrateThread, which reset
                // _sessionId. But the critical section may not have been released so it will be
                // recovered by the new primary.
                return {ErrorCodes::CommandFailed,
                        "Recipient migration recovery document still exists"};
            }

            // Ensure the command's wait for writeConcern will until the recovery document is
            // deleted.
            repl::ReplClientInfo::forClient(opCtx->getClient()).setLastOpToSystemLastOpTime(opCtx);

            return Status::OK();
        }

        if (_state < kEnteredCritSec) {
            return {ErrorCodes::CommandFailed,
                    "recipient critical section has not yet been entered"};
        }

        // Fulfill the promise to let the migrateThread release the critical section.
        invariant(_canReleaseCriticalSectionPromise);
        if (!_canReleaseCriticalSectionPromise->getFuture().isReady()) {
            _canReleaseCriticalSectionPromise->emplaceValue(clearShardCatalogCache);
        }

        threadFinishedFuture = _migrateThreadFinishedPromise->getFuture();
    }

    // Wait for the migrateThread to finish
    const auto threadFinishState = threadFinishedFuture.get(opCtx);

    if (threadFinishState != kDone) {
        return {ErrorCodes::CommandFailed, "exitCriticalSection failed"};
    }

    LOGV2_DEBUG(5899105,
                2,
                "Succeeded releasing recipient critical section",
                "migrationId"_attr = _migrationId,
                "requested"_attr = sessionId);

    return Status::OK();
}

MigrationDestinationManager::IndexesAndIdIndex MigrationDestinationManager::getCollectionIndexes(
    OperationContext* opCtx,
    const NamespaceString& nss,
    const ShardId& fromShardId,
    const boost::optional<CollectionRoutingInfo>& cri,
    boost::optional<Timestamp> afterClusterTime,
    bool expandSimpleCollation) {
    auto fromShard =
        uassertStatusOK(Grid::get(opCtx)->shardRegistry()->getShard(opCtx, fromShardId));

    std::vector<BSONObj> donorIndexSpecs;
    BSONObj donorIdIndexSpec;

    // Get the collection indexes and options from the donor shard.

    // Do not hold any locks while issuing remote calls.
    invariant(!shard_role_details::getLocker(opCtx)->isLocked());

    ListIndexes listIndexesCmd(nss);
    if (cri) {
        listIndexesCmd.setShardVersion(cri->getShardVersion(fromShardId));
    }
    if (afterClusterTime) {
        repl::ReadConcernArgs args(LogicalTime(*afterClusterTime),
                                   repl::ReadConcernLevel::kLocalReadConcern);
        listIndexesCmd.setReadConcern(args);
    }
    if (gFeatureFlagAllBinariesSupportRawDataOperations.isEnabled(
            VersionContext::getDecoration(opCtx),
            serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
        listIndexesCmd.setRawData(true);
    }

    // Get indexes by calling listIndexes against the donor.
    auto indexes = uassertStatusOK(
        fromShard->runExhaustiveCursorCommand(opCtx,
                                              ReadPreferenceSetting(ReadPreference::PrimaryOnly),
                                              nss.dbName(),
                                              listIndexesCmd.toBSON(),
                                              Milliseconds(-1)));
    for (auto&& spec : indexes.docs) {
        if (spec[IndexDescriptor::kClusteredFieldName]) {
            // The 'clustered' index is implicitly created upon clustered collection creation.
            continue;
        }

        // The listIndexes command always includes a 'collation' field in its output. However,
        // unless 'expandSimpleCollation' is true, the caller expects a normalized index
        // specification, in which case the 'collation' field should be omitted when it
        // represents the simple collation. Apply normalization here to ensure compatibility
        // with storage index specs.
        // TODO (SERVER-119573): Remove this normalization once listIndexes returns specs
        // compatible with the storage format.
        spec = IndexCatalog::normalizeIndexSpecFromListIndexes(spec);

        if (auto indexNameElem = spec[IndexDescriptor::kIndexNameFieldName];
            indexNameElem.type() == BSONType::string &&
            indexNameElem.valueStringData() == IndexConstants::kIdIndexName) {
            // The _id index always uses the collection's default collation and so there is no need
            // to add the collation field to attempt to disambiguate.
            donorIdIndexSpec = spec;
        } else if (expandSimpleCollation && !spec[IndexDescriptor::kCollationFieldName]) {
            BSONObjBuilder builder;
            for (auto&& [fieldName, elem] : spec) {
                if (fieldName != IndexDescriptor::kOriginalSpecFieldName ||
                    elem.Obj().hasField(IndexDescriptor::kCollationFieldName)) {
                    builder.append(elem);
                    continue;
                }

                BSONObjBuilder originalSpecBuilder{
                    builder.subobjStart(IndexDescriptor::kOriginalSpecFieldName)};
                originalSpecBuilder.appendElements(elem.Obj());
                originalSpecBuilder.append(IndexDescriptor::kCollationFieldName,
                                           CollationSpec::kSimpleSpec);
            }
            builder.append(IndexDescriptor::kCollationFieldName, CollationSpec::kSimpleSpec);
            spec = builder.obj();
        }

        donorIndexSpecs.push_back(spec);
    }

    return {donorIndexSpecs, donorIdIndexSpec};
}


MigrationDestinationManager::CollectionOptionsAndUUID
MigrationDestinationManager::getCollectionOptions(OperationContext* opCtx,
                                                  const NamespaceStringOrUUID& nssOrUUID,
                                                  const ShardId& fromShardId,
                                                  const boost::optional<DatabaseVersion>& dbVersion,
                                                  boost::optional<Timestamp> afterClusterTime) {
    auto fromShard =
        uassertStatusOK(Grid::get(opCtx)->shardRegistry()->getShard(opCtx, fromShardId));

    BSONObj fromOptions;

    ListCollections listCollectionsCmd;
    listCollectionsCmd.setDbName(nssOrUUID.dbName());
    if (nssOrUUID.isNamespaceString()) {
        listCollectionsCmd.setFilter(BSON("name" << nssOrUUID.nss().coll()));
    } else {
        listCollectionsCmd.setFilter(BSON("info.uuid" << nssOrUUID.uuid()));
    }
    if (gFeatureFlagAllBinariesSupportRawDataOperations.isEnabled(
            VersionContext::getDecoration(opCtx),
            serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
        listCollectionsCmd.setRawData(true);
    }

    if (dbVersion) {
        generic_argument_util::setDbVersionIfPresent(listCollectionsCmd, *dbVersion);
    }

    if (afterClusterTime) {
        repl::ReadConcernArgs args(LogicalTime(*afterClusterTime),
                                   repl::ReadConcernLevel::kLocalReadConcern);
        listCollectionsCmd.setReadConcern(args);
    }

    // Get collection options by calling listCollections against the from shard.
    auto infosRes = uassertStatusOK(
        fromShard->runExhaustiveCursorCommand(opCtx,
                                              ReadPreferenceSetting(ReadPreference::PrimaryOnly),
                                              nssOrUUID.dbName(),
                                              listCollectionsCmd.toBSON(),
                                              Milliseconds(-1)));

    auto infos = infosRes.docs;
    uassert(ErrorCodes::NamespaceNotFound,
            str::stream() << "expected listCollections against the primary shard for "
                          << nssOrUUID.toStringForErrorMsg() << " to return 1 entry, but got "
                          << infos.size() << " entries",
            infos.size() == 1);


    BSONObj entry = infos.front();

    // The entire options include both the settable options under the 'options' field in the
    // listCollections response, and the UUID under the 'info' field.
    BSONObjBuilder fromOptionsBob;

    if (entry["options"].isABSONObj()) {
        fromOptionsBob.appendElements(entry["options"].Obj());
    }

    BSONObj info;
    if (entry["info"].isABSONObj()) {
        info = entry["info"].Obj();
    }

    uassert(ErrorCodes::InvalidUUID,
            str::stream() << "The from shard did not return a UUID for collection "
                          << nssOrUUID.toStringForErrorMsg()
                          << " as part of its listCollections response: " << entry
                          << ", but this node expects to see a UUID.",
            !info["uuid"].eoo());

    auto fromUUID = info["uuid"].uuid();

    fromOptionsBob.append(info["uuid"]);
    fromOptions = fromOptionsBob.obj();

    return {fromOptions, UUID::fromCDR(fromUUID)};
}

namespace {
/**
 * Drops any index in the collection not included in the given index list.
 */
void _dropLocalIndexes(OperationContext* opCtx,
                       const NamespaceString& nss,
                       const std::vector<BSONObj>& donorIndexSpecs) {
    // Determine which indexes exist on the local collection that don't exist on the donor's
    // collection.
    DBDirectClient client(opCtx);
    auto indexes = listIndexesEmptyListIfMissing(
        opCtx, nss, ListIndexesInclude::kNothing, /*isRawDataRequest=*/true);

    // The listIndexes command always includes a 'collation' field in each index spec as of
    // SERVER-89953, even if it has a simple collation. In contrast, `donorIndexSpecs` are
    // normalized, which means that the 'collation' field is omitted when it is a simple collation.
    // Therefore, we normalize the listIndexes output here to enable direct comparison between both
    // formats.
    // TODO (SERVER-119573): Remove this normalization once listIndexes output matches storage
    // format.
    const auto& normalizedSpecs = IndexCatalog::normalizeIndexSpecsFromListIndexes(indexes);

    for (auto&& recipientIndex : normalizedSpecs) {
        bool dropIndex = true;
        for (auto&& donorIndex : donorIndexSpecs) {
            if (recipientIndex.woCompare(donorIndex) == 0) {
                dropIndex = false;
                break;
            }
        }
        // If the local index doesn't exist on the donor and isn't the _id index, drop it.
        auto indexNameElem = recipientIndex[IndexDescriptor::kIndexNameFieldName];
        if (indexNameElem.type() == BSONType::string && dropIndex &&
            !IndexDescriptor::isIdIndexPattern(
                recipientIndex[IndexDescriptor::kKeyPatternFieldName].Obj())) {
            DropIndexes dropIndexesCmd{nss};
            dropIndexesCmd.setIndex(indexNameElem.str());
            if (gFeatureFlagAllBinariesSupportRawDataOperations.isEnabled(
                    VersionContext::getDecoration(opCtx),
                    serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
                dropIndexesCmd.setRawData(true);
            }

            BSONObj info;
            if (!client.runCommand(nss.dbName(), dropIndexesCmd.toBSON(), info))
                uassertStatusOK(getStatusFromCommandResult(info));
        }
    }
}

/**
 * Creates the collection on the shard and clones the indexes and options.
 *
 * `strictIndexSync` determines how indexes are managed in case the collection already exists:
 * - If true, the resulting collection's indexes will be made to exactly match the specified specs.
 *   This involves dropping any indexes from the existing collection not in the specified specs,
 *   as well as waiting for in-progress index builds to ensure that they complete successfully.
 * - If false, indexes from the existing collection not in the specified specs are preserved,
 *   and in-progress index builds are not waited for, and handled as if they were already ready.
 */
void _cloneCollectionIndexesAndOptions(
    OperationContext* opCtx,
    const NamespaceString& nss,
    const CollectionOptionsAndIndexes& collectionOptionsAndIndexes,
    bool strictIndexSync) {
    writeConflictRetry(opCtx, "cloneCollectionIndexesAndOptions", nss, [&] {
        opCtx->checkForInterrupt();

        // 1. Create the collection (if it doesn't already exist) and create any indexes we are
        // missing (auto-heal indexes).

        // Checks that the collection's UUID matches the donor's.
        auto checkUUIDsMatch = [&](const Collection* collection) {
            uassert(ErrorCodes::NotWritablePrimary,
                    str::stream() << "Unable to create collection " << nss.toStringForErrorMsg()
                                  << " because the node is not primary",
                    repl::ReplicationCoordinator::get(opCtx)->canAcceptWritesFor(opCtx, nss));

            uassert(ErrorCodes::InvalidUUID,
                    str::stream()
                        << "Cannot create collection " << nss.toStringForErrorMsg()
                        << " because we already have an identically named collection with UUID "
                        << collection->uuid() << ", which differs from the donor's UUID "
                        << collectionOptionsAndIndexes.uuid
                        << ". Manually drop the collection on this shard if it contains data from "
                           "a previous incarnation of "
                        << nss.toStringForErrorMsg(),
                    collection->uuid() == collectionOptionsAndIndexes.uuid);
        };

        // If synchronizing indexes strictly, drop any indexes not in the specified index specs.
        if (strictIndexSync) {
            _dropLocalIndexes(opCtx, nss, collectionOptionsAndIndexes.indexSpecs);
        }

        // Check if there are missing indexes on the recipient shard from the donor.
        // For strict index synchronization, do not consider in-progress index builds. Otherwise,
        // consider in-progress index builds as ready. Then, if there are missing indexes and the
        // collection is not empty, fail the migration. On the other hand, if the collection is
        // empty, wait for index builds to finish if synchronizing indexes strictly.
        bool waitForInProgressIndexBuildCompletion = false;

        auto checkEmptyOrGetMissingIndexesFromDonor = [&](const CollectionPtr& collection) {
            auto indexCatalog = collection->getIndexCatalog();
            // We force the index comparison to only use the fields allowed by listIndexes and to
            // repair our index. Otherwise we might unnecessary fail the chunk migration due to
            // having some invalid/unused fields in the index spec.
            IndexCatalog::RemoveExistingIndexesFlags opts{!strictIndexSync,
                                                          &kAllowedListIndexesFieldNames};
            auto indexSpecs = indexCatalog->removeExistingIndexesNoChecks(
                opCtx, collection, collectionOptionsAndIndexes.indexSpecs, opts);
            if (!indexSpecs.empty()) {
                // Only allow indexes to be copied if the collection does not have any documents.
                std::string errMsg = "aborting, shard is missing " +
                    std::to_string(indexSpecs.size()) +
                    " indexes and collection is not empty. Non-trivial " +
                    "index creation should be scheduled manually. Missing indexes:";
                std::string separator = " ";
                for (const auto& spec : indexSpecs) {
                    if (spec.hasField("name")) {
                        errMsg += separator + std::string{spec.getStringField("name")};
                        separator = ", ";
                    }
                }
                uassert(ErrorCodes::CannotCreateCollection, errMsg, collection->isEmpty(opCtx));

                // If synchronizing indexes strictly, mark waitForInProgressIndexBuildCompletion as
                // true to wait for index builds to be finished after releasing the locks.
                waitForInProgressIndexBuildCompletion = strictIndexSync;
            }
            return indexSpecs;
        };

        {
            auto collection = acquireCollection(opCtx,
                                                CollectionAcquisitionRequest::fromOpCtx(
                                                    opCtx, nss, AcquisitionPrerequisites::kRead),
                                                MODE_IS);

            if (collection.exists()) {
                checkUUIDsMatch(collection.getCollectionPtr().get());
                auto indexSpecs =
                    checkEmptyOrGetMissingIndexesFromDonor(collection.getCollectionPtr());
                if (indexSpecs.empty()) {
                    return;
                }
            }
        }

        // Before acquiring the exclusive collection lock for cloning the remaining indexes, wait
        // for index builds to finish if synchronizing indexes strictly.
        if (waitForInProgressIndexBuildCompletion) {
            if (MONGO_unlikely(
                    hangMigrationRecipientBeforeWaitingNoIndexBuildInProgress.shouldFail())) {
                LOGV2(7677900, "Hanging before waiting for in-progress index builds to finish");
                hangMigrationRecipientBeforeWaitingNoIndexBuildInProgress.pauseWhileSet();
            }

            IndexBuildsCoordinator::get(opCtx)->awaitNoIndexBuildInProgressForCollection(
                opCtx, collectionOptionsAndIndexes.uuid);
        }

        // Acquire the exclusive collection lock to eventually create the collection and clone the
        // remaining indexes.
        auto lockDeadline = opCtx->getServiceContext()->getPreciseClockSource()->now() +
            Milliseconds(migrationLockAcquisitionMaxWaitMS.load());
        AutoGetDb autoDb(opCtx, nss.dbName(), MODE_IX, lockDeadline);
        auto db = autoDb.ensureDbExists(opCtx);

        auto collection =
            acquireCollection(opCtx,
                              CollectionAcquisitionRequest::fromOpCtx(
                                  opCtx, nss, AcquisitionPrerequisites::kWrite, lockDeadline),
                              MODE_X);

        if (collection.exists()) {
            checkUUIDsMatch(collection.getCollectionPtr().get());
        } else {
            auto& dbName = nss.dbName();
            auto& uuid = collectionOptionsAndIndexes.uuid;
            try {
                auto acquisitionByUuid = acquireCollection(
                    opCtx,
                    CollectionAcquisitionRequest::fromOpCtx(opCtx,
                                                            NamespaceStringOrUUID{dbName, uuid},
                                                            AcquisitionPrerequisites::kWrite,
                                                            lockDeadline),
                    MODE_X);
                if (acquisitionByUuid.exists()) {
                    uasserted(
                        5860300,
                        str::stream()
                            << "Cannot create collection " << nss.toStringForErrorMsg()
                            << " with UUID " << uuid
                            << " because it conflicts with the UUID of an existing collection "
                            << acquisitionByUuid.nss().toStringForErrorMsg());
                }
                MONGO_UNREACHABLE_TASSERT(10339800);
            } catch (ExceptionFor<ErrorCodes::NamespaceNotFound>&) {

                // We do not have a collection by this name. Create it with the donor's options.
                OperationShardingState::ScopedAllowImplicitCollectionCreate_UNSAFE
                    unsafeCreateCollection(
                        opCtx, nss, /*forceCSRAsUnknownAfterCollectionCreation=*/true);
                WriteUnitOfWork wuow(opCtx);
                // The write fence will invalid and reload the acquisition on destruction, leaving
                // the acquisition pointing to the latest collection instance
                ScopedLocalCatalogWriteFence writeFence(opCtx, &collection);
                CollectionOptions collectionOptions = uassertStatusOK(
                    CollectionOptions::parse(collectionOptionsAndIndexes.options,
                                             CollectionOptions::ParseKind::parseForStorage));
                uassertStatusOK(db->userCreateNS(opCtx,
                                                 nss,
                                                 collectionOptions,
                                                 /*createDefaultIndexes=*/true,
                                                 collectionOptionsAndIndexes.idIndexSpec,
                                                 /*fromMigrate=*/true));
                wuow.commit();
            }
        }


        auto indexSpecs = checkEmptyOrGetMissingIndexesFromDonor(collection.getCollectionPtr());
        if (!indexSpecs.empty()) {
            WriteUnitOfWork wunit(opCtx);
            CollectionWriter collWriter(opCtx, &collection);
            IndexBuildsCoordinator::get(opCtx)->createIndexesOnEmptyCollection(
                opCtx, collWriter, indexSpecs, /*fromMigrate=*/true);
            wunit.commit();
        }
    });
}
}  // namespace

void MigrationDestinationManager::cloneCollectionIndexesAndOptions(
    OperationContext* opCtx,
    const NamespaceString& nss,
    const CollectionOptionsAndIndexes& collectionOptionsAndIndexes) {
    _cloneCollectionIndexesAndOptions(
        opCtx, nss, collectionOptionsAndIndexes, /* strictIndexSync = */ true);
}

void runMigrateThreadAttemptsWithBackoff(
    const CancellationToken& cancellationToken,
    RetryStrategy& retryStrategy,
    const std::function<std::unique_ptr<CancelableOperationContext>()>& makeOpCtx,
    const std::function<void(OperationContext*, Milliseconds)>& sleep,
    const std::function<void(OperationContext*, bool isRetry)>& attempt,
    const std::function<void(const Status&)>& onError) {
    for (bool isRetry = false;; isRetry = true) {
        const auto uniqueOpCtx = makeOpCtx();
        auto opCtx = uniqueOpCtx->get();

        try {
            if (isRetry) {
                if (const auto delay = retryStrategy.getNextRetryDelay(); delay > Milliseconds{0}) {
                    sleep(opCtx, delay);
                    retryStrategy.recordBackoff(delay);
                }
            }

            attempt(opCtx, isRetry);
            retryStrategy.recordSuccess(boost::none);
            return;
        } catch (...) {
            const auto status = exceptionToStatus();
            onError(status);

            if (cancellationToken.isCanceled() ||
                !retryStrategy.recordFailureAndEvaluateShouldRetry(
                    status, boost::none, {}, boost::none)) {
                return;
            }
        }
    }
}

void MigrationDestinationManager::_migrateThread(CancellationToken cancellationToken,
                                                 bool skipToCritSecTaken) {
    invariant(_sessionId);

    Client::initThread("migrateThread", getGlobalServiceContext()->getService());
    auto client = Client::getCurrent();
    const auto executor =
        Grid::get(client->getServiceContext())->getExecutorPool()->getFixedExecutor();
    auto makeOpCtx = [&] {
        auto opCtx = std::make_unique<CancelableOperationContext>(
            client->makeOperationContext(), cancellationToken, executor);
        if (AuthorizationManager::get((*opCtx)->getService())->isAuthEnabled()) {
            AuthorizationSession::get((*opCtx)->getClient())->grantInternalAuthorization();
        }
        return opCtx;
    };

    // Errors such as NotWritablePrimary can persist until the node steps down (canceling the
    // token) or becomes writable, so back off between attempts instead of spinning.
    primary_only_service_helpers::PrimaryOnlyServiceRetryStrategy retryStrategy(
        primary_only_service_helpers::kAlwaysRetryPredicate,
        [](const Status&) {},
        [](const Status&) {});

    runMigrateThreadAttemptsWithBackoff(
        cancellationToken,
        retryStrategy,
        makeOpCtx,
        [](OperationContext* opCtx, Milliseconds delay) { opCtx->sleepFor(delay); },
        [&](OperationContext* opCtx, bool isRetry) {
            if (isRetry && !migrationRecipientRecoveryDocumentExists(opCtx, *_sessionId)) {
                // No need to run any recovery.
                return;
            }

            // The outer OperationContext is used to hold the session checked out for the
            // duration of the recipient's side of the migration. This guarantees that if the
            // donor shard has failed over, then the new donor primary cannot bump the
            // txnNumber on this session while this node is still executing the recipient side
            // (which is important because otherwise, this node may create orphans after the
            // range deletion task on this node has been processed). The recipient will periodically
            // yield this session, but will verify the txnNumber has not changed before continuing,
            // preserving the guarantee that orphans cannot be created after the txnNumber is
            // advanced.
            {
                auto lk = std::lock_guard(*opCtx->getClient());
                opCtx->setLogicalSessionId(_lsid);
                opCtx->setTxnNumber(_txnNumber);
            }

            auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx);
            auto sessionTxnState = mongoDSessionCatalog->checkOutSession(opCtx);

            auto txnParticipant = TransactionParticipant::get(opCtx);
            txnParticipant.beginOrContinue(opCtx,
                                           {*opCtx->getTxnNumber()},
                                           /*autocommit=*/boost::none,
                                           TransactionParticipant::TransactionActions::kNone);
            // A failed attempt may have left work behind, so retries always run recovery.
            if (skipToCritSecTaken || isRetry) {
                _recoverMigration(opCtx);
            } else {
                _migrateDriver(opCtx);
            }
        },
        [&](const Status& status) {
            _setStateFail(str::stream() << "migrate failed: " << redact(status));
        });

    std::lock_guard<std::mutex> lk(_mutex);
    _sessionId.reset();
    _scopedReceiveChunk.reset();
    _isActiveCV.notify_all();

    // If we reached this point without having set _canReleaseCriticalSectionPromise we must be on
    // an error path. Just set the promise with error because it is illegal to leave it unset on
    // destruction.
    invariant(_canReleaseCriticalSectionPromise);
    if (!_canReleaseCriticalSectionPromise->getFuture().isReady()) {
        _canReleaseCriticalSectionPromise->setError(
            {ErrorCodes::CallbackCanceled, "explicitly breaking release critical section promise"});
    }
    _canReleaseCriticalSectionPromise.reset();

    invariant(_migrateThreadFinishedPromise);
    _migrateThreadFinishedPromise->emplaceValue(_state);
    _migrateThreadFinishedPromise.reset();
}

void MigrationDestinationManager::_migrateDriver(OperationContext* outerOpCtx) {
    invariant(isActive());
    invariant(_sessionId);
    invariant(_scopedReceiveChunk);
    invariant(!_min.isEmpty());
    invariant(!_max.isEmpty());

    boost::optional<Timer> timeInCriticalSection;
    boost::optional<MoveTimingHelper> timing;
    mongo::ScopeGuard timingSetMsgGuard{[this, &timing] {
        // Set the error message to MoveTimingHelper just before it is destroyed. The destructor
        // sends that message (among other things) to the ShardingLogging.
        if (timing) {
            std::lock_guard<std::mutex> sl(_mutex);
            timing->setCmdErrMsg(_errmsg);
        }
    }};

    // Scoped so that the clients and operation contexts used to clone and catch up are destroyed
    // before waiting for the critical section to be released.
    {
        // If this is a configShard, throw if we are draining. This is to avoid creating the
        // db/collections on the local catalog once we have already completed cleanup after drain.
        if (serverGlobalParams.clusterRole.has(ClusterRole::ConfigServer)) {
            checkConfigShardIsNotDraining(outerOpCtx);
        }

        timing.emplace(outerOpCtx, "to", _nss, _min, _max, /*steps=*/8, _toShard, _fromShard);

        LOGV2(22000,
              "Starting receiving end of chunk migration",
              "chunkMin"_attr = redact(_min),
              "chunkMax"_attr = redact(_max),
              logAttrs(_nss),
              "migrationId"_attr = _migrationId->toBSON(),
              "fromShard"_attr = _fromShard,
              "sessionId"_attr = *_sessionId);

        const auto initialState = getState();

        if (initialState == kAbort) {
            LOGV2_ERROR(22013,
                        "Migration abort requested before the migration started",
                        logAttrs(_nss),
                        "migrationId"_attr = _migrationId->toBSON());
            return;
        }

        invariant(initialState == kReady);

        auto donorCollectionOptionsAndIndexes = [&]() -> CollectionOptionsAndIndexes {
            auto [collOptions, uuid] =
                getCollectionOptions(outerOpCtx, _nss, _fromShard, boost::none, boost::none);
            auto [indexes, idIndex] =
                getCollectionIndexes(outerOpCtx, _nss, _fromShard, boost::none, boost::none);
            return {uuid, indexes, idIndex, collOptions};
        }();

        _collectionUuid = donorCollectionOptionsAndIndexes.uuid;

        auto fromShard = uassertStatusOK(
            Grid::get(outerOpCtx)->shardRegistry()->getShard(outerOpCtx, _fromShard));

        const ChunkRange range(_min, _max);

        // 1. Ensure any data which might have been left orphaned in the range being moved has been
        // deleted.
        const auto rangeDeletionWaitDeadline = outerOpCtx->fastClockSource().now() +
            Milliseconds(drainOverlappingRangeDeletionsOnStartTimeoutMS.load());

        while (runWithoutSession(outerOpCtx, [&] {
            return rangedeletionutil::checkForConflictingDeletions(
                outerOpCtx, range, donorCollectionOptionsAndIndexes.uuid);
        })) {
            LOGV2(22001,
                  "Migration paused because the requested range overlaps with a range already "
                  "scheduled for deletion",
                  logAttrs(_nss),
                  "migrationId"_attr = _migrationId->toBSON(),
                  "range"_attr = redact(range.toString()));

            auto status =
                CollectionShardingRuntime::waitForClean(outerOpCtx,
                                                        _nss,
                                                        donorCollectionOptionsAndIndexes.uuid,
                                                        range,
                                                        rangeDeletionWaitDeadline,
                                                        _isAuthoritative);

            if (!status.isOK() && status != ErrorCodes::ExceededTimeLimit) {
                // Don't overwrite kAbort with kFail if an explicit abort is in progress.
                if (getState() != kAbort) {
                    _setStateFail(redact(status.toString()));
                }
                return;
            }

            uassert(
                ErrorCodes::ExceededTimeLimit,
                "Migration failed because the orphans cleanup routine didn't clear yet a portion "
                "of the range being migrated that was previously owned by the recipient "
                "shard.",
                status != ErrorCodes::ExceededTimeLimit &&
                    outerOpCtx->fastClockSource().now() < rangeDeletionWaitDeadline);

            // If the filtering metadata was cleared while the range deletion task was ongoing, then
            // 'waitForClean' would return immediately even though there really is an ongoing range
            // deletion task. For that case, we loop again until there is no conflicting task in
            // config.rangeDeletions
            outerOpCtx->sleepFor(Milliseconds(1000));
        }

        // On the authoritative path the recipient serves point-in-time (PIT) filtering-metadata
        // reads from its local shard catalog. The donor sends the enclosing source chunk, which
        // spans the range the migration commit will refresh. This check is only needed on the
        // authoritative path. The source chunk is absent on the legacy path and on requests from
        // a pre-upgrade donor, so the check is skipped there.
        if (_enclosingChunk.has_value()) {
            ensurePITHistoryPreserved(outerOpCtx,
                                      donorCollectionOptionsAndIndexes.uuid,
                                      ShardingState::get(outerOpCtx)->shardId(),
                                      *_enclosingChunk,
                                      _nss,
                                      *_migrationId);
        }

        timing->done(1 /* step number */);
        migrateThreadHangAtStep1.pauseWhileSet();


        // 2. Create the parent collection and its indexes, if needed.
        // The conventional usage of retryable writes is to assign statement id's to all of
        // the writes done as part of the data copying so that _recvChunkStart is
        // conceptually a retryable write batch. However, we are using an alternate approach to do
        // those writes under an AlternativeClientRegion because 1) threading the statement id's
        // through to all the places where they are needed would make this code more complex, and 2)
        // some of the operations, like creating the collection or building indexes, are not
        // currently supported in retryable writes.
        outerOpCtx->setAlwaysInterruptAtStepDownOrUp_UNSAFE();
        {
            auto newClient =
                outerOpCtx->getServiceContext()->getService()->makeClient("MigrationCoordinator");
            AlternativeClientRegion acr(newClient);
            auto executor =
                Grid::get(outerOpCtx->getServiceContext())->getExecutorPool()->getFixedExecutor();
            auto altOpCtx = CancelableOperationContext(
                cc().makeOperationContext(), outerOpCtx->getCancellationToken(), executor);

            if (AuthorizationManager::get(altOpCtx->getService())->isAuthEnabled()) {
                AuthorizationSession::get(altOpCtx->getClient())->grantInternalAuthorization();
            }

            // Enable write blocking bypass to allow migrations to create the collection and indexes
            // even when user writes are blocked.
            WriteBlockBypass::get(altOpCtx.get()).set(true);
            ReplicaSetWriteBlockBypass::get(altOpCtx.get()).set(true);

            // The first migration must ensure that indexes match the provided specs exactly,
            // including dropping stale indexes remaining from previous versions of the collection.
            // Further migrations only do a best-effort attempt to auto-heal missing indexes.
            bool strictIndexSync = isFirstMigration(altOpCtx.get(), _nss);
            _cloneCollectionIndexesAndOptions(
                altOpCtx.get(), _nss, donorCollectionOptionsAndIndexes, strictIndexSync);

            timing->done(2 /* step number */);
            migrateThreadHangAtStep2.pauseWhileSet();
        }

        // Check for existing documents in the range before starting cloning:
        // this prevents mixing legitimate migration documents with spurious ones that may have
        // been incorrectly present due to historical reasons or range deleter bugs.
        {
            auto existingDocShardKey =
                checkForExistingDocumentsInRange(outerOpCtx,
                                                 _nss,
                                                 donorCollectionOptionsAndIndexes.uuid,
                                                 _shardKeyPattern,
                                                 range.getMin(),
                                                 range.getMax());

            if (existingDocShardKey) {
                std::string msg = str::stream()
                    << "Migration aborted: found existing document in range being migrated. "
                    << "Document with shard key " << *existingDocShardKey
                    << " already exists in range [" << range.getMin() << ", " << range.getMax()
                    << ") on recipient shard. Please investigate and remove "
                    << "spurious documents before retrying migration.";
                LOGV2(11365900,
                      "Migration aborted: found existing document",
                      "error"_attr = redact(msg),
                      "migrationId"_attr = _migrationId);
                _setStateFailNoLog(msg);
                return;
            }

            LOGV2_DEBUG(11095300,
                        3,
                        "Pre-cloning check passed: no existing documents found in migration range",
                        "nss"_attr = _nss,
                        "migrationId"_attr = _migrationId->toBSON(),
                        "range"_attr = range.toString());
        }

        {
            // 3. Insert a pending range deletion task for the incoming range.

            // Installing an IGNORED collection version since, if this range deletion task prevails,
            // it will mean that the migration has been aborted.
            rangedeletionutil::createAndPersistRangeDeletionTask(
                outerOpCtx,
                *_migrationId,
                _nss,
                donorCollectionOptionsAndIndexes.uuid,
                _fromShard,
                range,
                CleanWhenEnum::kNow,
                true,
                KeyPattern(_shardKeyPattern),
                ChunkVersion::IGNORED(),
                ShardingCatalogClient::writeConcernLocalHavingUpstreamWaiter());

            // It is illegal to wait for write concern with a session checked out, so persist the
            // range deletion task with an immediately satsifiable write concern and then wait for
            // majority after yielding the session.
            runWithoutSession(outerOpCtx, [&] {
                WriteConcernResult ignoreResult;
                auto latestOpTime =
                    repl::ReplClientInfo::forClient(outerOpCtx->getClient()).getLastOp();
                uassertStatusOK(waitForWriteConcern(outerOpCtx,
                                                    latestOpTime,
                                                    defaultMajorityWriteConcernDoNotUse(),
                                                    &ignoreResult));
            });

            timing->done(3 /* step number */);
            migrateThreadHangAtStep3.pauseWhileSet();
        }

        auto newClient =
            outerOpCtx->getServiceContext()->getService()->makeClient("MigrationCoordinator");
        AlternativeClientRegion acr(newClient);
        auto executor =
            Grid::get(outerOpCtx->getServiceContext())->getExecutorPool()->getFixedExecutor();
        auto newOpCtxPtr = CancelableOperationContext(
            cc().makeOperationContext(), outerOpCtx->getCancellationToken(), executor);
        auto opCtx = newOpCtxPtr.get();

        // The operation must proceed even while replica set writes are blocked on
        // the recipient.
        ReplicaSetWriteBlockBypass::get(opCtx).set(true);

        repl::OpTime lastOpApplied;
        {
            // 4. Initial bulk clone
            _setState(kClone);

            _sessionMigration->start(opCtx->getServiceContext());

            _chunkMarkedPending = true;  // no lock needed, only the migrate thread looks.

            {
                // Destructor of MigrationBatchFetcher is non-trivial. Therefore,
                // this scope has semantic significance.
                MigrationBatchFetcher<MigrationBatchInserter> fetcher{
                    outerOpCtx,
                    opCtx,
                    _nss,
                    *_sessionId,
                    _writeConcern,
                    _fromShard,
                    range,
                    *_migrationId,
                    *_collectionUuid,
                    _migrationCloningProgress,
                    chunkMigrationFetcherMaxBufferedSizeBytesPerThread.load()};
                fetcher.fetchAndScheduleInsertion();
            }
            opCtx->checkForInterrupt();
            lastOpApplied = _migrationCloningProgress->getMaxOptime();

            timing->done(4 /* step number */);
            migrateThreadHangAtStep4.pauseWhileSet();

            if (MONGO_unlikely(failMigrationOnRecipient.shouldFail())) {
                _setStateFail(str::stream() << "failing migration after cloning " << _getNumCloned()
                                            << " docs due to failMigrationOnRecipient failpoint");
                return;
            }
        }

        const BSONObj xferModsRequest = createTransferModsRequest(_nss, *_sessionId);

        {
            // 5. Do bulk of mods
            _setState(kCatchup);

            auto fetchBatchFn = [&](OperationContext* opCtx, BSONObj* nextBatch) {
                auto commandResponse = uassertStatusOKWithContext(
                    fromShard->runCommandWithIndefiniteRetries(
                        opCtx,
                        ReadPreferenceSetting(ReadPreference::PrimaryOnly),
                        DatabaseName::kAdmin,
                        xferModsRequest,
                        Shard::RetryPolicy::kStrictlyNotIdempotent),
                    "_transferMods failed: ");

                uassertStatusOKWithContext(
                    Shard::CommandResponse::getEffectiveStatus(commandResponse),
                    "_transferMods failed: ");

                *nextBatch = commandResponse.response;
                return nextBatch->getField("size").number() == 0;
            };

            auto applyModsFn = [&](OperationContext* opCtx, BSONObj nextBatch) {
                if (nextBatch["size"].number() == 0) {
                    // There are no more pending modifications to be applied. End the catchup phase
                    return false;
                }

                // In jumbo-chunk migrations the entire cloning phase may run under the critical
                // section.
                // The recipient can't tell whether a given migration is jumbo, so we always treat
                // cloning work as non-deprioritizable.
                admission::execution_control::ScopedTaskTypeNonDeprioritizable deprioGuard(opCtx);

                if (!_applyMigrateOp(opCtx, nextBatch)) {
                    return true;
                }
                ShardingStatistics::get(opCtx).countBytesClonedOnCatchUpOnRecipient.addAndFetch(
                    nextBatch["size"].number());

                const int maxIterations = 3600 * 50;

                int i;
                for (i = 0; i < maxIterations; i++) {
                    opCtx->checkForInterrupt();
                    outerOpCtx->checkForInterrupt();

                    uassert(
                        ErrorCodes::CommandFailed,
                        str::stream()
                            << "Migration aborted while waiting for replication at catch up stage, "
                            << _migrationId->toBSON(),
                        getState() != kAbort);

                    if (runWithoutSession(outerOpCtx, [&] {
                            return opReplicatedEnough(opCtx, lastOpApplied, _writeConcern);
                        })) {
                        return true;
                    }

                    if (i > 100) {
                        LOGV2(22003,
                              "secondaries having hard time keeping up with migrate",
                              logAttrs(_nss),
                              "migrationId"_attr = _migrationId->toBSON());
                    }

                    sleepmillis(20);
                }

                uassert(ErrorCodes::CommandFailed,
                        "Secondary can't keep up with migrate",
                        i != maxIterations);

                return true;
            };

            auto updatedTime = fetchAndApplyBatch(opCtx, applyModsFn, fetchBatchFn);
            lastOpApplied = (updatedTime == repl::OpTime()) ? lastOpApplied : updatedTime;

            timing->done(5 /* step number */);
            migrateThreadHangAtStep5.pauseWhileSet();
        }

        {
            // Pause to wait for replication. This will prevent us from going into critical section
            // until we're ready.

            LOGV2(22004,
                  "Waiting for replication to catch up before entering critical section",
                  logAttrs(_nss),
                  "migrationId"_attr = _migrationId->toBSON());
            LOGV2_DEBUG_OPTIONS(4817411,
                                2,
                                {logv2::LogComponent::kShardMigrationPerf},
                                "Starting majority commit wait on recipient",
                                logAttrs(_nss),
                                "migrationId"_attr = _migrationId->toBSON());

            runWithoutSession(outerOpCtx, [&] {
                auto awaitReplicationResult =
                    repl::ReplicationCoordinator::get(opCtx)->awaitReplication(
                        opCtx, lastOpApplied, defaultMajorityWriteConcernDoNotUse());
                uassertStatusOKWithContext(awaitReplicationResult.status,
                                           awaitReplicationResult.status.codeString());
            });

            LOGV2(22005,
                  "Chunk data replicated successfully.",
                  "migrationId"_attr = _migrationId->toBSON(),
                  logAttrs(_nss));
            LOGV2_DEBUG_OPTIONS(4817412,
                                2,
                                {logv2::LogComponent::kShardMigrationPerf},
                                "Finished majority commit wait on recipient",
                                logAttrs(_nss),
                                "migrationId"_attr = _migrationId->toBSON());
        }

        {
            // 6. Wait for commit
            _setState(kSteady);
            migrateThreadHangAfterSteadyTransition.pauseWhileSet();

            bool transferAfterCommit = false;
            while (getState() == kSteady || getState() == kCommitStart) {
                opCtx->checkForInterrupt();
                outerOpCtx->checkForInterrupt();

                // Make sure we do at least one transfer after recv'ing the commit message. If we
                // aren't sure that at least one transfer happens *after* our state changes to
                // COMMIT_START, there could be mods still on the FROM shard that got logged
                // *after* our _transferMods but *before* the critical section.
                if (getState() == kCommitStart) {
                    transferAfterCommit = true;
                }

                auto res = uassertStatusOKWithContext(
                    fromShard->runCommandWithIndefiniteRetries(
                        opCtx,
                        ReadPreferenceSetting(ReadPreference::PrimaryOnly),
                        DatabaseName::kAdmin,
                        xferModsRequest,
                        Shard::RetryPolicy::kStrictlyNotIdempotent),
                    "_transferMods failed in STEADY STATE: ");

                uassertStatusOKWithContext(Shard::CommandResponse::getEffectiveStatus(res),
                                           "_transferMods failed in STEADY STATE: ");

                auto mods = res.response;

                if (mods["size"].number() > 0) {
                    // In jumbo-chunk migrations the entire cloning phase may run under the critical
                    // section.
                    // The recipient can't tell whether a given migration is jumbo, so we always
                    // treat cloning work as non-deprioritizable.
                    admission::execution_control::ScopedTaskTypeNonDeprioritizable deprioGuard(
                        opCtx);

                    // These documents were already accepted by the donor, possibly with validation
                    // bypassed, so do not revalidate them on the recipient.
                    DisableDocumentValidation documentValidationDisabler(
                        opCtx,
                        DocumentValidationSettings::kDisableSchemaValidationForInternalOp |
                            DocumentValidationSettings::kDisableInternalValidation);
                    (void)_applyMigrateOp(opCtx, mods);
                    lastOpApplied = repl::ReplClientInfo::forClient(opCtx->getClient()).getLastOp();
                    continue;
                }

                if (getState() == kAbort) {
                    LOGV2(22006,
                          "Migration aborted while transferring mods",
                          logAttrs(_nss),
                          "migrationId"_attr = _migrationId->toBSON());
                    return;
                }

                // We know we're finished when:
                // 1) The from side has told us that it has locked writes (COMMIT_START)
                // 2) We've checked at least one more time for un-transmitted mods
                if (getState() == kCommitStart && transferAfterCommit == true) {
                    if (runWithoutSession(outerOpCtx, [&] {
                            return _flushPendingWrites(opCtx, lastOpApplied);
                        })) {
                        break;
                    }
                }

                // Only sleep if we aren't committing
                if (getState() == kSteady)
                    sleepmillis(10);
            }

            if (getState() == kFail || getState() == kAbort) {
                _setStateFail("timed out waiting for commit");
                return;
            }

            timing->done(6 /* step number */);
            migrateThreadHangAtStep6.pauseWhileSet();
        }

        runWithoutSession(outerOpCtx, [&] { _sessionMigration->join(); });
        if (_sessionMigration->getState() ==
            SessionCatalogMigrationDestination::State::ErrorOccurred) {
            _setStateFail(redact(_sessionMigration->getErrMsg()));
            return;
        }

        timing->done(7 /* step number */);
        migrateThreadHangAtStep7.pauseWhileSet();

        const auto critSecReason = criticalSectionReason(*_sessionId);

        try {
            runWithoutSession(outerOpCtx, [&] {
                MigrationRecipientRecoveryDocument recoveryDoc;
                bool clearShardCatalogCache;
                {
                    std::lock_guard<std::mutex> lg(_mutex);
                    recoveryDoc = {
                        *_migrationId, _nss, *_sessionId, range, _fromShard, _lsid, _txnNumber};
                    clearShardCatalogCache = _clearShardCatalogCache;
                }
                // Persist the donor's instruction so the value survives failover and the recovery
                // path re-acquires the critical section with the same behavior.
                recoveryDoc.setClearShardCatalogCache(clearShardCatalogCache);
                // Persist the migration recipient recovery document so that in case of failover,
                // the new primary will resume the MigrationDestinationManager and retake the
                // critical section.
                migrationutil::persistMigrationRecipientRecoveryDocument(opCtx, recoveryDoc);
                hangMigrationRecipientAfterPersistingRecoveryDoc.pauseWhileSet();

                LOGV2_DEBUG(5899113,
                            2,
                            "Persisted migration recipient recovery document",
                            "sessionId"_attr = _sessionId,
                            logAttrs(_nss),
                            "migrationId"_attr = _migrationId);

                // Enter critical section. Ensure it has been majority commited before
                // _recvChunkCommit returns success to the donor, so that if the recipient steps
                // down, the critical section is kept taken while the donor commits the migration.
                // The donor decides whether the metadata must be cleared: the legacy path clears
                // it, the authoritative path installs the post-migration metadata directly.
                // TODO (SERVER-98118): Remove the clearShardCatalogCache flag once v9.0 becomes
                // last-LTS.
                ShardingRecoveryService::get(opCtx)->acquireRecoverableCriticalSectionBlockWrites(
                    opCtx,
                    _nss,
                    critSecReason,
                    defaultMajorityWriteConcernDoNotUse(),
                    clearShardCatalogCache,
                    Milliseconds(migrationLockAcquisitionMaxWaitMS.load()));

                LOGV2(5899114,
                      "Entered migration recipient critical section",
                      logAttrs(_nss),
                      "migrationId"_attr = _migrationId);
                timeInCriticalSection.emplace();
            });
        } catch (const DBException& ex) {
            // Something failed when acquiring the critical section. Clean up and fail the
            // migration.
            LOGV2(11608900,
                  "Failed to acquire the migration recipient critical section",
                  "ex"_attr = ex,
                  "migrationId"_attr = _migrationId);

            // Make sure the critical section is completely released.
            ShardingRecoveryService::get(opCtx)->releaseRecoverableCriticalSection(
                opCtx,
                _nss,
                critSecReason,
                defaultMajorityWriteConcernDoNotUse(),
                ShardingRecoveryService::NoCustomAction());

            // Delete the recovery document, since the critical section is definitely not
            // active.
            migrationutil::deleteMigrationRecipientRecoveryDocument(opCtx, *_migrationId);
            LOGV2_DEBUG(
                11608901,
                1,
                "Deleted migration recipient recovery document after critical acquisition failure",
                "migrationId"_attr = _migrationId);

            // Fail the migration and end the recipient state machine here.
            _setStateFail(str::stream()
                          << "Failed when acquiring the migration recipient critical section: "
                          << redact(ex.toString()));
            return;
        }

        // At this point, the critical section has been engaged.
        {
            // Make sure we don't overwrite a FAIL or ABORT state.
            std::lock_guard<std::mutex> sl(_mutex);
            if (_state != kFail && _state != kAbort) {
                _state = kEnteredCritSec;
                _stateChangedCV.notify_all();
            }
        }
    }

    invariant(timeInCriticalSection);
    _awaitReleaseAndCompleteMigration(outerOpCtx, *timeInCriticalSection);

    timing->done(8 /* step number */);
}

void MigrationDestinationManager::_recoverMigration(OperationContext* outerOpCtx) {
    invariant(isActive());
    invariant(_sessionId);
    invariant(_scopedReceiveChunk);
    invariant(!_min.isEmpty());
    invariant(!_max.isEmpty());

    {
        outerOpCtx->setAlwaysInterruptAtStepDownOrUp_UNSAFE();
        auto newClient =
            outerOpCtx->getServiceContext()->getService()->makeClient("MigrationCoordinator");
        AlternativeClientRegion acr(newClient);
        auto executor =
            Grid::get(outerOpCtx->getServiceContext())->getExecutorPool()->getFixedExecutor();
        auto newOpCtxPtr = CancelableOperationContext(
            cc().makeOperationContext(), outerOpCtx->getCancellationToken(), executor);
        auto opCtx = newOpCtxPtr.get();

        // Note: Not honoring 'migrationLockAcquisitionMaxWaitMS' because this is a recovery path
        // where the critical section had (potentially) already been granted previously.
        // The behavior persisted in the recovery document is honored so that the value chosen by
        // the donor before failover is preserved.
        // TODO (SERVER-98118): Remove the clearShardCatalogCache flag once v9.0 becomes last-LTS.
        ShardingRecoveryService::get(opCtx)->acquireRecoverableCriticalSectionBlockWrites(
            opCtx,
            _nss,
            criticalSectionReason(*_sessionId),
            defaultMajorityWriteConcernDoNotUse(),
            _clearShardCatalogCache);

        LOGV2_DEBUG(6064501,
                    2,
                    "Reacquired migration recipient critical section",
                    "sessionId"_attr = *_sessionId,
                    logAttrs(_nss),
                    "migrationId"_attr = _migrationId);

        {
            std::lock_guard<std::mutex> sl(_mutex);
            _state = kEnteredCritSec;
            _stateChangedCV.notify_all();
        }

        LOGV2(6064503,
              "Recovered migration recipient",
              "sessionId"_attr = *_sessionId,
              logAttrs(_nss),
              "migrationId"_attr = _migrationId);
    }

    _awaitReleaseAndCompleteMigration(outerOpCtx, Timer());
}

void MigrationDestinationManager::_awaitReleaseAndCompleteMigration(
    OperationContext* outerOpCtx, const Timer& timeInCriticalSection) {
    outerOpCtx->setAlwaysInterruptAtStepDownOrUp_UNSAFE();
    auto newClient =
        outerOpCtx->getServiceContext()->getService()->makeClient("MigrationCoordinator");
    AlternativeClientRegion acr(newClient);
    auto executor =
        Grid::get(outerOpCtx->getServiceContext())->getExecutorPool()->getFixedExecutor();
    auto newOpCtxPtr = CancelableOperationContext(
        cc().makeOperationContext(), outerOpCtx->getCancellationToken(), executor);
    auto opCtx = newOpCtxPtr.get();

    // Wait until signaled to exit the critical section and then release it.
    runWithoutSession(outerOpCtx, [&] {
        awaitCriticalSectionReleaseSignalAndCompleteMigration(opCtx, timeInCriticalSection);
    });

    _setState(kDone);
}

bool MigrationDestinationManager::_applyMigrateOp(OperationContext* opCtx, const BSONObj& xfer) {
    bool didAnything = false;
    long long changeInOrphans = 0;
    long long totalDocs = 0;

    // Deleted documents
    if (xfer["deleted"].isABSONObj()) {
        BSONObjIterator i(xfer["deleted"].Obj());
        while (i.more()) {
            totalDocs++;
            const auto collection =
                acquireCollection(opCtx,
                                  CollectionAcquisitionRequest(_nss,
                                                               PlacementConcern::kPretendUnsharded,
                                                               repl::ReadConcernArgs::get(opCtx),
                                                               AcquisitionPrerequisites::kWrite),
                                  MODE_IX);
            uassert(ErrorCodes::ConflictingOperationInProgress,
                    str::stream() << "Collection " << _nss.toStringForErrorMsg()
                                  << " was dropped in the middle of the migration",
                    collection.exists());

            BSONObj id = i.next().Obj();

            // Do not apply delete if doc does not belong to the chunk being migrated
            BSONObj fullObj;
            if (Helpers::findById(opCtx, _nss, id, fullObj)) {
                if (!isDocumentKeyInRange(fullObj, _min, _max, _shardKeyPattern)) {
                    if (MONGO_unlikely(failMigrationReceivedOutOfRangeOperation.shouldFail())) {
                        MONGO_UNREACHABLE;
                    }
                    continue;
                }
            }

            const auto numDeleted = writeConflictRetry(opCtx, "transferModsDeletes", _nss, [&] {
                return deleteObjects(opCtx,
                                     collection,
                                     id,
                                     /*justOne=*/true,
                                     /*god=*/false,
                                     /*fromMigrate=*/true);
            });

            if (numDeleted > 0) {
                changeInOrphans--;
            }
            didAnything = true;
        }
    }

    // Inserted or updated documents
    if (xfer["reload"].isABSONObj()) {
        BSONObjIterator i(xfer["reload"].Obj());
        while (i.more()) {
            totalDocs++;
            auto collection =
                acquireCollection(opCtx,
                                  CollectionAcquisitionRequest(_nss,
                                                               PlacementConcern::kPretendUnsharded,
                                                               repl::ReadConcernArgs::get(opCtx),
                                                               AcquisitionPrerequisites::kWrite),
                                  MODE_IX);
            uassert(ErrorCodes::ConflictingOperationInProgress,
                    str::stream() << "Collection " << _nss.toStringForErrorMsg()
                                  << " was dropped in the middle of the migration",
                    collection.exists());

            BSONObj updatedDoc = i.next().Obj();

            // do not apply insert/update if doc does not belong to the chunk being migrated
            if (!isDocumentKeyInRange(updatedDoc, _min, _max, _shardKeyPattern)) {
                if (MONGO_unlikely(failMigrationReceivedOutOfRangeOperation.shouldFail())) {
                    MONGO_UNREACHABLE;
                }
                continue;
            }

            // We are in write lock here, so sure we aren't killing
            writeConflictRetry(opCtx, "transferModsUpdates", _nss, [&] {
                BSONObj localDoc;
                if (willOverrideLocalId(
                        opCtx, _nss, _min, _max, _shardKeyPattern, updatedDoc, &localDoc)) {
                    // Exception will abort migration cleanly
                    LOGV2_ERROR_OPTIONS(
                        16977,
                        {logv2::UserAssertAfterLog()},
                        "Cannot migrate chunk because the local document has the same _id as the "
                        "reloaded remote document",
                        "localDoc"_attr = redact(localDoc),
                        "remoteDoc"_attr = redact(updatedDoc),
                        logAttrs(_nss),
                        "migrationId"_attr = _migrationId->toBSON());
                }

                migrateThreadHangAfterTransferModsOverrideCheck.pauseWhileSet();

                auto res = Helpers::upsert(opCtx, collection, updatedDoc, true);
                if (!res.upsertedId.isEmpty()) {
                    changeInOrphans++;
                }
            });

            didAnything = true;
        }
    }

    if (changeInOrphans != 0) {
        rangedeletionutil::persistUpdatedNumOrphans(
            opCtx, *_collectionUuid, ChunkRange(_min, _max), changeInOrphans);
    }

    ShardingStatistics::get(opCtx).countDocsClonedOnCatchUpOnRecipient.addAndFetch(totalDocs);

    return didAnything;
}

bool MigrationDestinationManager::_flushPendingWrites(OperationContext* opCtx,
                                                      const repl::OpTime& lastOpApplied) {
    if (!opReplicatedEnough(opCtx, lastOpApplied, _writeConcern)) {
        repl::OpTime op(lastOpApplied);
        static Occasionally sampler;
        if (sampler.tick()) {
            LOGV2(22007,
                  "Migration commit waiting for majority replication; waiting until the last "
                  "operation applied has been replicated",
                  logAttrs(_nss),
                  "migrationId"_attr = _migrationId->toBSON(),
                  "chunkMin"_attr = redact(_min),
                  "chunkMax"_attr = redact(_max),
                  "lastOpApplied"_attr = op);
        }
        return false;
    }

    LOGV2(22008,
          "Migration commit succeeded flushing to secondaries",
          logAttrs(_nss),
          "migrationId"_attr = _migrationId->toBSON(),
          "chunkMin"_attr = redact(_min),
          "chunkMax"_attr = redact(_max));

    return true;
}

void MigrationDestinationManager::awaitCriticalSectionReleaseSignalAndCompleteMigration(
    OperationContext* opCtx, const Timer& timeInCriticalSection) {
    // Wait until the migrate thread is signaled to release the critical section
    LOGV2_DEBUG(5899111,
                3,
                "Waiting for release critical section signal",
                "migrationId"_attr = _migrationId);
    invariant(_canReleaseCriticalSectionPromise);
    const bool clearShardCatalogCache = _canReleaseCriticalSectionPromise->getFuture().get(opCtx);

    _setState(kExitCritSec);

    // On the authoritative path the post-migration metadata is already installed into the shard
    // catalog while the critical section was held, so the refresh is skipped. Only the legacy path
    // refreshes the filtering metadata before exiting the critical section.
    if (clearShardCatalogCache) {
        LOGV2_DEBUG(5899112,
                    3,
                    "Refreshing filtering metadata before exiting critical section",
                    "migrationId"_attr = _migrationId);

        bool refreshFailed = false;
        try {
            if (MONGO_unlikely(migrationRecipientFailPostCommitRefresh.shouldFail())) {
                uasserted(ErrorCodes::InternalError, "skipShardFilteringMetadataRefresh failpoint");
            }

            FilteringMetadataCache::get(opCtx)->forceCollectionMetadataRefresh_DEPRECATED(opCtx,
                                                                                          _nss);
            FilteringMetadataCache::get(opCtx)->waitForCollectionFlush(opCtx, _nss);
        } catch (const DBException& ex) {
            LOGV2_DEBUG(5899103,
                        2,
                        "Post-migration commit refresh failed on recipient",
                        logAttrs(_nss),
                        "migrationId"_attr = _migrationId,
                        "error"_attr = redact(ex));
            refreshFailed = true;
        }

        if (refreshFailed) {
            auto scopedCsr = CollectionShardingRuntime::acquireExclusive(opCtx, _nss);
            scopedCsr->clearCollectionMetadata(opCtx);
        }
    }

    // If the failpoint is set, clear the filtering metadata to force a refresh for the next
    // operation that consults the shard catalog.
    if (MONGO_unlikely(migrationRecipientFailPostCommitRefresh.shouldFail())) {
        auto scopedCsr = CollectionShardingRuntime::acquireExclusive(opCtx, _nss);
        scopedCsr->clearCollectionMetadata(opCtx);
    }

    // Release the critical section
    LOGV2_DEBUG(5899110, 3, "Exiting critical section", "migrationId"_attr = _migrationId);
    const auto critSecReason = criticalSectionReason(*_sessionId);

    ShardingRecoveryService::get(opCtx)->releaseRecoverableCriticalSection(
        opCtx,
        _nss,
        critSecReason,
        defaultMajorityWriteConcernDoNotUse(),
        ShardingRecoveryService::NoCustomAction());

    const auto timeInCriticalSectionMs = timeInCriticalSection.millis();
    ShardingStatistics::get(opCtx).totalRecipientCriticalSectionTimeMillis.addAndFetch(
        timeInCriticalSectionMs);

    LOGV2(5899108,
          "Exited migration recipient critical section",
          logAttrs(_nss),
          "migrationId"_attr = _migrationId,
          "durationMillis"_attr = timeInCriticalSectionMs);

    // Delete the recovery document
    migrationutil::deleteMigrationRecipientRecoveryDocument(opCtx, *_migrationId);
}

void MigrationDestinationManager::_cancelAndJoinMigrateThread() {
    boost::optional<UUID> migrationId;
    stdx::thread migrateThreadHandle;
    boost::optional<SharedSemiFuture<State>> migrateThreadFinishedFuture;
    {
        std::lock_guard<std::mutex> sl(_mutex);
        // Cancel any migrateThread work.
        _cancellationSource.cancel();

        if (_migrateThreadFinishedPromise) {
            migrateThreadFinishedFuture = _migrateThreadFinishedPromise->getFuture();
        }

        migrationId = _migrationId;
        migrateThreadHandle = std::exchange(_migrateThreadHandle, {});
    }

    // Wait for the migrateThread to finish.
    if (migrateThreadFinishedFuture) {
        LOGV2(8991401,
              "Waiting for migrate thread to finish",
              logAttrs(_nss),
              "migrationId"_attr = _migrationId);
        migrateThreadFinishedFuture->wait();
    }

    if (migrateThreadHandle.joinable()) {
        LOGV2_DEBUG(12510301,
                    2,
                    "Start waiting for the existing migrate thread to complete",
                    "migrationId"_attr = migrationId);
        migrateThreadHandle.join();
        LOGV2_DEBUG(12510302,
                    2,
                    "Finished waiting for the existing migrate thread to complete",
                    "migrationId"_attr = migrationId);
    }
}

void MigrationDestinationManager::onStepUpBegin(OperationContext* opCtx, long long term) {
    std::lock_guard<std::mutex> sl(_mutex);
    auto newCancellationSource = CancellationSource();
    std::swap(_cancellationSource, newCancellationSource);
}

void MigrationDestinationManager::onStepDown() {
    _cancelAndJoinMigrateThread();
}

void MigrationDestinationManager::onShutdown() {
    _cancelAndJoinMigrateThread();
}

boost::optional<BSONObj> MigrationDestinationManager::checkForExistingDocumentsInRange(
    OperationContext* opCtx,
    const NamespaceString& nss,
    const UUID& collUuid,
    const BSONObj& shardKeyPattern,
    const BSONObj& min,
    const BSONObj& max) {
    // Acquire collection to scan for existing documents.
    auto collection = acquireCollection(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kRead),
        MODE_IS);

    uassert(ErrorCodes::NamespaceNotFound,
            str::stream() << "Cannot find collection " << nss.toStringForErrorMsg(),
            collection.exists());

    // Verify collection UUID matches (safety check).
    uassert(ErrorCodes::InvalidUUID,
            str::stream() << "Collection UUID mismatch during migration. Expected "
                          << collUuid.toString() << " but found "
                          << collection.getCollectionPtr()->uuid().toString(),
            collection.uuid() == collUuid);

    // Find a shard key prefixed index to use for the scan.
    const auto shardKeyIdx = findShardKeyPrefixedIndex(
        opCtx, collection.getCollectionPtr(), shardKeyPattern, /*requireSingleKey=*/false);

    uassert(ErrorCodes::IndexNotFound,
            str::stream() << "Could not find shard key index for pattern " << shardKeyPattern
                          << " on collection " << nss.toStringForErrorMsg(),
            shardKeyIdx);

    // Extend bounds to match the index width and strip field names for the index scan.
    // When the range max is the global max (all fields MaxKey), use makeUpperInclusive=true
    // so trailing fields are padded with MaxKey instead of MinKey, and use inclusive upper
    // bound so the scan detects documents whose shard key is exactly MaxKey. See SERVER-121533.
    const KeyPattern kp(shardKeyIdx->keyPattern());
    const bool isMaxGlobal = kp.isGlobalMax(max);
    const auto extendedMin = Helpers::toKeyFormat(kp.extendRangeBound(min, false));
    const auto extendedMax = Helpers::toKeyFormat(kp.extendRangeBound(max, isMaxGlobal));
    const auto boundInclusion = isMaxGlobal ? BoundInclusion::kIncludeBothStartAndEndKeys
                                            : BoundInclusion::kIncludeStartKeyOnly;
    auto exec = InternalPlanner::shardKeyIndexScan(opCtx,
                                                   collection,
                                                   *shardKeyIdx,
                                                   extendedMin,
                                                   extendedMax,
                                                   boundInclusion,
                                                   PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                   InternalPlanner::FORWARD);

    BSONObj doc;
    PlanExecutor::ExecState state = exec->getNext(&doc, nullptr);

    if (state == PlanExecutor::ADVANCED) {
        // Found an index key in the range - reconstruct the shard key from index values:
        // this avoids the need to load the full document in shardKeyIndexScan() with
        // InternalPlanner::IXSCAN_FETCH. Index key format: {"": value1, "": value2, ...}, we need
        // to map these to proper field names from the shard key pattern.

        BSONObjBuilder shardKeyBuilder;
        BSONObjIterator indexKeyIter(doc);
        BSONObjIterator shardKeyPatternIter(shardKeyPattern);

        // Map index key values to shard key field names.
        while (indexKeyIter.more() && shardKeyPatternIter.more()) {
            BSONElement indexValue = indexKeyIter.next();
            BSONElement shardKeyField = shardKeyPatternIter.next();

            // Append the index value with the proper field name from shard key pattern.
            shardKeyBuilder.appendAs(indexValue, shardKeyField.fieldName());
        }

        BSONObj reconstructedShardKey = shardKeyBuilder.obj();

        LOGV2_DEBUG(11095301,
                    3,
                    "Found index key in range, reconstructed shard key from index data",
                    "indexKey"_attr = doc,
                    "shardKeyPattern"_attr = shardKeyPattern,
                    "reconstructedShardKey"_attr = reconstructedShardKey);

        return reconstructedShardKey;
    } else if (state == PlanExecutor::IS_EOF) {
        // No documents found in the range.
        return boost::none;
    } else {
        // Error occurred during scan.
        uasserted(ErrorCodes::InternalError,
                  str::stream() << "Error while scanning for existing documents in range [" << min
                                << ", " << max << ") on collection " << nss.toStringForErrorMsg()
                                << ": " << PlanExecutor::stateToStr(state));
    }
}

bool MigrationDestinationManager::migrationWouldDropPITHistory(OperationContext* opCtx,
                                                               const UUID& collUuid,
                                                               const ShardId& recipientShardId,
                                                               const ChunkRange& enclosingChunk) {
    // Oldest timestamp the storage engine still retains a snapshot for. A point-in-time read below
    // it is rejected with SnapshotTooOld, so it is the exact lower bound of PIT reachability.
    auto oldestTimestamp = opCtx->getServiceContext()->getStorageEngine()->getOldestTimestamp();

    const auto overriddenPitWindowToPreserveInSecs =
        gMigrationRecipientPITHistoryToPreserveInSecs.load();
    boost::optional<uint32_t> overriddenOldestTimestampInSecs;
    if (MONGO_unlikely(overriddenPitWindowToPreserveInSecs >= 0)) {
        const auto currTime = VectorClock::get(opCtx)->getTime();
        const auto currTimeSeconds = currTime.clusterTime().asTimestamp().getSecs();
        const auto preserveSecs = static_cast<unsigned>(overriddenPitWindowToPreserveInSecs);
        overriddenOldestTimestampInSecs =
            (currTimeSeconds > preserveSecs) ? (currTimeSeconds - preserveSecs) : 0U;
    }

    // A stored chunk drops PIT history when it is owned by another shard, is not fully covered by
    // 'enclosingChunk', and its most recent ownership transition is still reachable by PIT reads.
    // The uncovered portion is deleted on refresh without a committed chunk to replace its history.
    // The two queries below only return chunks that overlap 'enclosingChunk', so overlap need not
    // be rechecked here.
    //
    // A chunk not currently owned by the recipient may record it as a past owner or, after the
    // setFCV clone (which persists every chunk), may not mention it at all. Its history cannot be
    // trusted to tell the two apart, since the CSRS trims and resets it. Either way,
    // onCurrentShardSince (the newest ownership transition) bounds the reachability of any past
    // ownership by this shard, so history need not be scanned.
    const auto isConflict = [&](const ChunkType& chunk) {
        if (chunk.getShard() == recipientShardId) {
            return false;
        }
        if (!enclosingChunk.overlaps(chunk.getRange())) {
            return false;
        }
        const auto& onCurrentShardSince = chunk.getOnCurrentShardSince();
        if (!onCurrentShardSince ||
            (!overriddenOldestTimestampInSecs && *onCurrentShardSince <= oldestTimestamp) ||
            (overriddenOldestTimestampInSecs &&
             onCurrentShardSince->getSecs() <= *overriddenOldestTimestampInSecs)) {
            return false;
        }
        return !enclosingChunk.covers(chunk.getRange());
    };

    DBDirectClient client(opCtx);

    const auto findsConflict = [&](FindCommandRequest findOp) {
        auto bson = client.findOne(std::move(findOp));
        if (bson.isEmpty()) {
            return false;
        }
        const auto chunk =
            uassertStatusOK(ChunkType::parseFromConfigBSON(bson, OID(), Timestamp()));
        return isConflict(chunk);
    };

    // Stored chunks are non-overlapping and indexed by {collectionUUID, min}, so at most two chunks
    // could be "broken" by the given `enclosingChunk`: one broken by the lower boundary and one by
    // the upper boundary. Read them with two bounded queries instead of scanning the whole
    // collection (mirrors reconcileOverlappingChunks()): the single chunk whose `min` is below the
    // enclosingChunk but whose range may extend into it, and the chunk with the greatest `min`
    // falling within 'enclosingChunk', which is the only one of those that may extend past its max.
    {
        FindCommandRequest findOp{NamespaceString::kConfigShardCatalogChunksNamespace};
        findOp.setFilter(BSON(ChunkType::collectionUUID()
                              << collUuid << ChunkType::min()
                              << BSON("$lt" << enclosingChunk.getMin())));
        findOp.setSort(BSON(ChunkType::min() << -1));
        if (findsConflict(std::move(findOp))) {
            return true;
        }
    }

    {
        FindCommandRequest findOp{NamespaceString::kConfigShardCatalogChunksNamespace};
        findOp.setFilter(
            BSON(ChunkType::collectionUUID()
                 << collUuid << ChunkType::min()
                 << BSON("$gte" << enclosingChunk.getMin() << "$lt" << enclosingChunk.getMax())));
        findOp.setSort(BSON(ChunkType::min() << -1));
        if (findsConflict(std::move(findOp))) {
            return true;
        }
    }

    return false;
}

void MigrationDestinationManager::ensurePITHistoryPreserved(OperationContext* opCtx,
                                                            const UUID& collUuid,
                                                            const ShardId& recipientShardId,
                                                            const ChunkRange& enclosingChunk,
                                                            const NamespaceString& nss,
                                                            const UUID& migrationId) {
    if (!migrationWouldDropPITHistory(opCtx, collUuid, recipientShardId, enclosingChunk)) {
        return;
    }

    // By default abort so the uncovered portion keeps its PIT-reachable ownership history. The
    // escape-hatch parameter lets the migration proceed anyway, accepting that PIT reads on this
    // recipient may observe incorrect ownership for the affected range.
    uassert(ErrorCodes::ConflictingOperationInProgress,
            str::stream() << "Migration aborted: committing it would drop point-in-time "
                             "reachable ownership history for a chunk only partially covered by "
                             "source chunk "
                          << enclosingChunk.toString()
                          << ". Set the allowMigrationsToDropRecipientPITHistory server "
                             "parameter to bypass this check.",
            allowMigrationsToDropRecipientPITHistory.load());

    LOGV2_WARNING(13104601,
                  "Proceeding with a chunk migration that drops point-in-time reachable "
                  "ownership history on the recipient because "
                  "allowMigrationsToDropRecipientPITHistory is enabled",
                  logAttrs(nss),
                  "migrationId"_attr = migrationId.toBSON(),
                  "enclosingChunk"_attr = redact(enclosingChunk.toString()));
}

}  // namespace mongo
