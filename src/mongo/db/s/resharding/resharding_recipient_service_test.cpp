// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/s/resharding/resharding_recipient_service.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/json.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/timestamp.h"
#include "mongo/client/dbclient_cursor.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/global_catalog/chunk_manager.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/global_catalog/type_collection_common_types_gen.h"
#include "mongo/db/hierarchical_cancelable_operation_context_factory.h"
#include "mongo/db/index_builds/index_builds_coordinator_mock.h"
#include "mongo/db/keypattern.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/op_observer/op_observer_registry.h"
#include "mongo/db/persistent_task_store.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/repl/primary_only_service_test_fixture.h"
#include "mongo/db/repl/repl_client_info.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/repl/storage_interface_mock.h"
#include "mongo/db/router_role/routing_cache/catalog_cache.h"
#include "mongo/db/s/migration_destination_manager.h"
#include "mongo/db/s/resharding/donor_oplog_id_gen.h"
#include "mongo/db/s/resharding/resharding_change_event_o2_field_gen.h"
#include "mongo/db/s/resharding/resharding_data_copy_util.h"
#include "mongo/db/s/resharding/resharding_data_replication.h"
#include "mongo/db/s/resharding/resharding_donor_recipient_common.h"
#include "mongo/db/s/resharding/resharding_oplog_applier_progress_gen.h"
#include "mongo/db/s/resharding/resharding_oplog_fetcher_progress_gen.h"
#include "mongo/db/s/resharding/resharding_recipient_service_external_state.h"
#include "mongo/db/s/resharding/resharding_service_test_helpers.h"
#include "mongo/db/s/resharding/resharding_util.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/lock_manager/locker.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/sharding_environment/sharding_test_fixture_common.h"
#include "mongo/db/versioning_protocol/chunk_version.h"
#include "mongo/db/versioning_protocol/database_version.h"
#include "mongo/executor/task_executor.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/atomic.h"
#include "mongo/platform/random.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/log_capture.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/functional.h"
#include "mongo/util/future.h"
#include "mongo/util/uuid.h"

#include <initializer_list>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>

#include <absl/container/node_hash_map.h>
#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest


namespace mongo {
namespace {

MONGO_FAIL_POINT_DEFINE(failToCreateReshardingDataReplicationForTest);

using RecipientStateTransitionController =
    resharding_service_test_helpers::StateTransitionController<RecipientStateEnum>;
using PauseDuringStateTransitions =
    resharding_service_test_helpers::PauseDuringStateTransitions<RecipientStateEnum>;
using OpObserverForTest = resharding_service_test_helpers::
    StateTransitionControllerOpObserver<RecipientStateEnum, ReshardingRecipientDocument>;
const ShardId recipientShardId{"myShardId"};
const long approxBytesToCopy = 10000;
const long approxDocumentsToCopy = 100;

std::vector<BSONObj> sourceCollectionIndexSpecs;
const std::vector<BSONObj> tempReshardingCollectionIndexSpecs;

const BSONObj sourceCollectionOptions = BSONObj();
BSONObj tempReshardingCollectionOptions = BSONObj();

template <typename DocumentType>
DocumentType getPersistedStateDocument(OperationContext* opCtx,
                                       const NamespaceString& nss,
                                       boost::optional<UUID> reshardingUUID) {
    DBDirectClient client(opCtx);
    auto query = reshardingUUID ? BSON(DocumentType::kReshardingUUIDFieldName << *reshardingUUID)
                                : BSONObj{};
    auto doc = client.findOne(nss, query);
    return DocumentType::parse(
        doc, IDLParserContext("reshardingRecipientServiceTest::getPersistedStateDocument"));
}

ReshardingRecipientDocument getPersistedRecipientDocument(
    OperationContext* opCtx, boost::optional<UUID> reshardingUUID = boost::none) {
    return getPersistedStateDocument<ReshardingRecipientDocument>(
        opCtx, NamespaceString::kRecipientReshardingOperationsNamespace, reshardingUUID);
}

ReshardingCoordinatorDocument getPersistedCoordinatorDocument(
    OperationContext* opCtx, boost::optional<UUID> reshardingUUID = boost::none) {
    return getPersistedStateDocument<ReshardingCoordinatorDocument>(
        opCtx, NamespaceString::kConfigReshardingOperationsNamespace, reshardingUUID);
}

RecipientStateEnum getRecipientPhaseOnDisk(OperationContext* opCtx) {
    return getPersistedRecipientDocument(opCtx).getMutableState().getState();
}

repl::OplogEntry findSingleReshardDoneCatchUpOplogEntry(OperationContext* opCtx,
                                                        const NamespaceString& sourceNss) {
    DBDirectClient client(opCtx);
    FindCommandRequest findRequest{NamespaceString::kRsOplogNamespace};
    findRequest.setFilter(BSON("ns" << sourceNss.toString_forTest() << "o2.reshardDoneCatchUp"
                                    << BSON("$exists" << true)));
    auto cursor = client.find(std::move(findRequest));
    ASSERT_TRUE(cursor->more()) << "ReshardDoneCatchUp oplog entry not found";
    repl::OplogEntry op(cursor->next());
    ASSERT_FALSE(cursor->more()) << "Found multiple ReshardDoneCatchUp oplog entries: "
                                 << op.getEntry() << " and " << cursor->nextSafe();
    return op;
}

class DataReplicationForTest : public ReshardingDataReplicationInterface {
public:
    DataReplicationForTest() {
        if (failToCreateReshardingDataReplicationForTest.shouldFail()) {
            uasserted(ErrorCodes::InternalError, "Failed to create DataReplicationForTest");
        }
    }
    SemiFuture<void> runUntilStrictlyConsistent(
        std::shared_ptr<executor::TaskExecutor> executor,
        std::shared_ptr<executor::TaskExecutor> cleanupExecutor,
        CancellationToken cancelToken,
        std::shared_ptr<HierarchicalCancelableOperationContextFactory> opCtxFactory,
        const mongo::Date_t& startConfigTxnCloneTime) override {
        return makeReadyFutureWith([] {}).semi();
    };

    void startOplogApplication() override {};

    void prepareForCriticalSection() override {};

    SharedSemiFuture<void> awaitCloningDone() override {
        return makeReadyFutureWith([] {}).share();
    };

    SharedSemiFuture<void> awaitStrictlyConsistent() override {
        return makeReadyFutureWith([] {}).share();
    };

    void shutdown() override {}

    void join() override {}
};

struct CleanupExecutorDependentState {
    std::shared_ptr<executor::TaskExecutor> cleanupExecutor;
    Atomic<int> pendingCleanupWork{0};
    Atomic<bool> quiescedFulfilled{false};
    SharedPromise<void> quiesced;
    SharedPromise<bool> joinedWithCleanupWorkPending;
};

class CleanupExecutorDependentDataReplication : public DataReplicationForTest {
public:
    explicit CleanupExecutorDependentDataReplication(
        std::shared_ptr<CleanupExecutorDependentState> state)
        : _state(std::move(state)) {}

    SemiFuture<void> runUntilStrictlyConsistent(
        std::shared_ptr<executor::TaskExecutor> executor,
        std::shared_ptr<executor::TaskExecutor> cleanupExecutor,
        CancellationToken cancelToken,
        std::shared_ptr<HierarchicalCancelableOperationContextFactory> opCtxFactory,
        const mongo::Date_t& startConfigTxnCloneTime) override {
        _state->cleanupExecutor = std::move(cleanupExecutor);
        return _state->quiesced.getFuture().semi();
    }

    void shutdown() override {
        _state->pendingCleanupWork.fetchAndAdd(1);
        ExecutorFuture<void>(_state->cleanupExecutor).getAsync([state = _state](Status) {
            state->pendingCleanupWork.fetchAndSubtract(1);
            if (!state->quiescedFulfilled.swap(true)) {
                state->quiesced.emplaceValue();
            }
        });
    }

    void join() override {
        _state->joinedWithCleanupWorkPending.emplaceValue(_state->pendingCleanupWork.load() > 0);
    }

private:
    std::shared_ptr<CleanupExecutorDependentState> _state;
};

class ExternalStateForTestImpl {
public:
    enum class ExternalFunction {
        kRefreshCatalogCache,
        kGetTrackedCollectionRoutingInfo,
        kGetCollectionOptions,
        kGetCollectionIndexes,
        kEnsureReshardingStashCollectionsEmpty,
        kMakeDataReplication,
    };

    ShardId myShardId(ServiceContext* serviceContext) const {
        return recipientShardId;
    }

    void refreshCatalogCache(OperationContext* opCtx, const NamespaceString& nss) {
        _maybeThrowErrorForFunction(opCtx, ExternalFunction::kRefreshCatalogCache);
    }

    CollectionRoutingInfo getTrackedCollectionRoutingInfo(OperationContext* opCtx,
                                                          const NamespaceString& nss) {
        _maybeThrowErrorForFunction(opCtx, ExternalFunction::kGetTrackedCollectionRoutingInfo);
        invariant(nss == _sourceNss);

        const OID epoch = OID::gen();
        std::vector<ChunkType> chunks = {ChunkType{
            _sourceUUID,
            ChunkRange{BSON(_currentShardKey << MINKEY), BSON(_currentShardKey << MAXKEY)},
            ChunkVersion({epoch, Timestamp(1, 1)}, {100, 0}),
            _someDonorId}};

        auto rt = RoutingTableHistory::makeNew(_sourceNss,
                                               _sourceUUID,
                                               BSON(_currentShardKey << 1),
                                               false, /* unsplittable */
                                               /*defaultCollator=*/nullptr,
                                               /*unique=*/false,
                                               epoch,
                                               Timestamp(1, 1),
                                               /*timeseriesFields=*/boost::none,
                                               /*reshardingFields=*/boost::none,
                                               /*allowMigrations=*/true,
                                               chunks);
        return CollectionRoutingInfo{
            CurrentChunkManager(
                ShardingTestFixtureCommon::makeStandaloneRoutingTableHistory(std::move(rt))),
            DatabaseTypeValueHandle(DatabaseType{
                nss.dbName(), _someDonorId, DatabaseVersion(UUID::gen(), Timestamp(1, 1))})};
    }

    MigrationDestinationManager::CollectionOptionsAndUUID getCollectionOptions(
        OperationContext* opCtx,
        const NamespaceString& nss,
        const UUID& uuid,
        boost::optional<Timestamp> afterClusterTime,
        std::string_view reason) {
        _maybeThrowErrorForFunction(opCtx, ExternalFunction::kGetCollectionOptions);
        if (nss == _sourceNss) {
            return {sourceCollectionOptions, uuid};
        } else {
            // The indexes for the temporary collection isn't retrieved via the ExternalState.
            // So this piece of the code is not reachable at the moment. This is why in the unit
            // tests for mismatched index specs, we set sourceCollectionIndexSpecs instead of
            // tempReshardingCollectionIndexSpecs.
            return {tempReshardingCollectionOptions, uuid};
        }
    }

    MigrationDestinationManager::CollectionOptionsAndUUID getCollectionOptions(
        OperationContext* opCtx,
        const NamespaceString& nss,
        const UUID& uuid,
        boost::optional<Timestamp> afterClusterTime,
        std::string_view reason,
        const ShardId& fromShardId) {
        _maybeThrowErrorForFunction(opCtx, ExternalFunction::kGetCollectionOptions);
        return getCollectionOptions(opCtx, nss, uuid, afterClusterTime, reason);
    }

    MigrationDestinationManager::IndexesAndIdIndex getCollectionIndexes(
        OperationContext* opCtx,
        const NamespaceString& nss,
        const UUID& uuid,
        Timestamp afterClusterTime,
        std::string_view reason,
        bool expandSimpleCollation) {
        invariant(nss == _sourceNss);
        _maybeThrowErrorForFunction(opCtx, ExternalFunction::kGetCollectionIndexes);
        if (nss == _sourceNss) {
            return {sourceCollectionIndexSpecs, BSONObj()};
        } else {
            return {tempReshardingCollectionIndexSpecs, BSONObj()};
        }
    }

    void route(
        OperationContext* opCtx,
        const NamespaceString& nss,
        std::string_view reason,
        unique_function<void(OperationContext* opCtx, const CollectionRoutingInfo& cri)> callback) {
        callback(opCtx, getTrackedCollectionRoutingInfo(opCtx, nss));
    }

    void updateCoordinatorDocument(OperationContext* opCtx,
                                   const BSONObj& query,
                                   const BSONObj& update) {
        auto coll = acquireCollection(opCtx,
                                      CollectionAcquisitionRequest::fromOpCtx(
                                          opCtx,
                                          NamespaceString::kConfigReshardingOperationsNamespace,
                                          AcquisitionPrerequisites::kWrite),
                                      MODE_IX);
        Helpers::update(opCtx, coll, query, update);
    }

    void clearCollectionMetadataOnTempReshardingCollection(
        OperationContext* opCtx, const NamespaceString& tempReshardingNss) {
        stdx::unordered_set<NamespaceString> namespacesToRefresh{tempReshardingNss};
        resharding::clearCollectionMetadata(
            opCtx, namespacesToRefresh, /*scheduleAsyncRefresh=*/true);
    }

    void ensureReshardingStashCollectionsEmpty(
        OperationContext* opCtx,
        const UUID& sourceUUID,
        const std::vector<DonorShardFetchTimestamp>& donorShards) {
        _maybeThrowErrorForFunction(opCtx,
                                    ExternalFunction::kEnsureReshardingStashCollectionsEmpty);

        for (const auto& donor : donorShards) {
            auto stashNss =
                resharding::getLocalConflictStashNamespace(sourceUUID, donor.getShardId());
            const auto stashColl =
                acquireCollection(opCtx,
                                  CollectionAcquisitionRequest::fromOpCtx(
                                      opCtx, stashNss, AcquisitionPrerequisites::kRead),
                                  MODE_IS);
            uassert(10494621,
                    "Resharding completed with non-empty stash collections",
                    !stashColl.exists() || stashColl.getCollectionPtr()->isEmpty(opCtx));
        }
    }

    std::unique_ptr<ReshardingDataReplicationInterface> makeDataReplication(
        OperationContext* opCtx,
        ReshardingMetrics* metrics,
        ReshardingApplierMetricsMap* applierMetrics,
        const CommonReshardingMetadata& metadata,
        const std::vector<DonorShardFetchTimestamp>& donorShards,
        std::size_t oplogBatchTaskCount,
        Timestamp cloneTimestamp,
        bool cloningDone,
        bool storeOplogFetcherProgress,
        bool relaxed) {
        if (_shouldSkipCloning.is_initialized()) {
            ASSERT_EQ(cloningDone, *_shouldSkipCloning);
        }

        _maybeThrowErrorForFunction(opCtx, ExternalFunction::kMakeDataReplication);
        setDataReplicationStarted();
        if (_cleanupExecutorDependentState) {
            return std::make_unique<CleanupExecutorDependentDataReplication>(
                _cleanupExecutorDependentState);
        }
        return std::make_unique<DataReplicationForTest>();
    }

    void makeDataReplicationDependOnCleanupExecutor(
        std::shared_ptr<CleanupExecutorDependentState> state) {
        _cleanupExecutorDependentState = std::move(state);
    }

    void throwUnrecoverableErrorIn(RecipientStateEnum phase, ExternalFunction func) {
        _errorFunction = std::make_tuple(phase, func);
    }

    // Runs 'hook' on the recipient's thread right before the error set by throwUnrecoverableErrorIn
    // is thrown, which is before the recipient moves to kError.
    void runBeforeSimulatedError(unique_function<void(OperationContext*)> hook) {
        _beforeSimulatedError = std::move(hook);
    }

    void notifyNewInstanceStarted() {
        std::lock_guard guard(_instanceStateMutex);
        _instanceSpecificState = std::make_unique<InstanceSpecificState>();
    }

    bool setDataReplicationStarted() {
        std::lock_guard guard(_instanceStateMutex);
        return _instanceSpecificState->dataReplicationRunning = true;
    }

    bool isDataReplicationRunning() {
        std::lock_guard guard(_instanceStateMutex);
        return _instanceSpecificState->dataReplicationRunning;
    }

    void setShouldSkipCloning(bool shouldSkipCloning) {
        _shouldSkipCloning.emplace(shouldSkipCloning);
    }

private:
    struct InstanceSpecificState {
        bool dataReplicationRunning = false;
    };

    const std::string_view _currentShardKey = "oldKey";

    const NamespaceString _sourceNss =
        NamespaceString::createNamespaceString_forTest("sourcedb", "sourcecollection");
    const UUID _sourceUUID = UUID::gen();

    const ShardId _someDonorId{"myDonorId"};

    boost::optional<std::tuple<RecipientStateEnum, ExternalFunction>> _errorFunction = boost::none;
    unique_function<void(OperationContext*)> _beforeSimulatedError;
    boost::optional<bool> _shouldSkipCloning = boost::none;
    std::shared_ptr<CleanupExecutorDependentState> _cleanupExecutorDependentState;

    std::mutex _instanceStateMutex;
    std::unique_ptr<InstanceSpecificState> _instanceSpecificState =
        std::make_unique<InstanceSpecificState>();

    void _maybeThrowErrorForFunction(OperationContext* opCtx, ExternalFunction func) {
        if (_errorFunction) {
            auto [expectedPhase, expectedFunction] = *_errorFunction;

            if (getRecipientPhaseOnDisk(opCtx) == expectedPhase && func == expectedFunction) {
                if (_beforeSimulatedError) {
                    _beforeSimulatedError(opCtx);
                }
                uasserted(ErrorCodes::InternalError, "Simulating unrecoverable error for testing");
            }
        }
    }
};

class ExternalStateForTest : public ReshardingRecipientService::RecipientStateMachineExternalState {
public:
    ExternalStateForTest(std::shared_ptr<ExternalStateForTestImpl> impl =
                             std::make_shared<ExternalStateForTestImpl>())
        : _impl(impl) {}

    ShardId myShardId(ServiceContext* serviceContext) const override {
        return _impl->myShardId(serviceContext);
    }

    void refreshCatalogCache(OperationContext* opCtx, const NamespaceString& nss) override {
        _impl->refreshCatalogCache(opCtx, nss);
    }

    CollectionRoutingInfo getTrackedCollectionRoutingInfo(OperationContext* opCtx,
                                                          const NamespaceString& nss) override {
        return _impl->getTrackedCollectionRoutingInfo(opCtx, nss);
    }

    void setShouldSkipCloning(bool shouldSkipCloning) {
        _impl->setShouldSkipCloning(shouldSkipCloning);
    }

    MigrationDestinationManager::CollectionOptionsAndUUID getCollectionOptions(
        OperationContext* opCtx,
        const NamespaceString& nss,
        const UUID& uuid,
        boost::optional<Timestamp> afterClusterTime,
        std::string_view reason) override {
        return _impl->getCollectionOptions(opCtx, nss, uuid, afterClusterTime, reason);
    }

    MigrationDestinationManager::CollectionOptionsAndUUID getCollectionOptions(
        OperationContext* opCtx,
        const NamespaceString& nss,
        const UUID& uuid,
        boost::optional<Timestamp> afterClusterTime,
        std::string_view reason,
        const ShardId& fromShardId) override {
        return _impl->getCollectionOptions(opCtx, nss, uuid, afterClusterTime, reason, fromShardId);
    }

    MigrationDestinationManager::IndexesAndIdIndex getCollectionIndexes(
        OperationContext* opCtx,
        const NamespaceString& nss,
        const UUID& uuid,
        Timestamp afterClusterTime,
        std::string_view reason,
        bool expandSimpleCollation) override {
        return _impl->getCollectionIndexes(
            opCtx, nss, uuid, afterClusterTime, reason, expandSimpleCollation);
    }

    void route(OperationContext* opCtx,
               const NamespaceString& nss,
               std::string_view reason,
               unique_function<void(OperationContext* opCtx, const CollectionRoutingInfo& cri)>
                   callback) override {
        _impl->route(opCtx, nss, reason, std::move(callback));
    }

    void updateCoordinatorDocument(OperationContext* opCtx,
                                   const BSONObj& query,
                                   const BSONObj& update) override {
        _impl->updateCoordinatorDocument(opCtx, query, update);
    }

    void clearCollectionMetadataOnTempReshardingCollection(
        OperationContext* opCtx, const NamespaceString& tempReshardingNss) override {}

    void ensureReshardingStashCollectionsEmpty(
        OperationContext* opCtx,
        const UUID& sourceUUID,
        const std::vector<DonorShardFetchTimestamp>& donorShards) override {
        _impl->ensureReshardingStashCollectionsEmpty(opCtx, sourceUUID, donorShards);
    }

    std::unique_ptr<ReshardingDataReplicationInterface> makeDataReplication(
        OperationContext* opCtx,
        ReshardingMetrics* metrics,
        ReshardingApplierMetricsMap* applierMetrics,
        const CommonReshardingMetadata& metadata,
        const std::vector<DonorShardFetchTimestamp>& donorShards,
        std::size_t oplogBatchTaskCount,
        Timestamp cloneTimestamp,
        bool cloningDone,
        bool storeOplogFetcherProgress,
        bool relaxed) override {
        return _impl->makeDataReplication(opCtx,
                                          metrics,
                                          applierMetrics,
                                          metadata,
                                          donorShards,
                                          oplogBatchTaskCount,
                                          cloneTimestamp,
                                          cloningDone,
                                          storeOplogFetcherProgress,
                                          relaxed);
    }

private:
    std::shared_ptr<ExternalStateForTestImpl> _impl;
};

class ReshardingRecipientServiceForTest : public ReshardingRecipientService {
public:
    explicit ReshardingRecipientServiceForTest(
        ServiceContext* serviceContext, std::shared_ptr<ExternalStateForTestImpl> externalStateImpl)
        : ReshardingRecipientService(serviceContext),
          _serviceContext(serviceContext),
          _externalStateImpl(externalStateImpl) {}

    std::shared_ptr<repl::PrimaryOnlyService::Instance> constructInstance(
        BSONObj initialState) override {
        _externalStateImpl->notifyNewInstanceStarted();
        return std::make_shared<RecipientStateMachine>(
            this,
            ReshardingRecipientDocument::parse(
                initialState, IDLParserContext{"ReshardingRecipientServiceForTest"}),
            std::make_unique<ExternalStateForTest>(_externalStateImpl),
            _serviceContext);
    }

private:
    ServiceContext* _serviceContext;
    std::shared_ptr<ExternalStateForTestImpl> _externalStateImpl;
};

struct AbortOptions {
    bool isUserCancelled = false;

    BSONObj toBSON() const {
        BSONObjBuilder bob;
        bob.append("isUserCancelled", isUserCancelled);
        return bob.obj();
    }
};

struct TestOptions {
    bool isAlsoDonor;
    bool skipCloningAndApplying;
    bool skipCloning;
    bool skipBuildingIndexes = false;
    bool noChunksToCopy;
    bool storeOplogFetcherProgress = true;
    bool performVerification = true;
    boost::optional<AbortOptions> abortOptions;

    BSONObj toBSON() const {
        BSONObjBuilder bob;
        bob.append("isAlsoDonor", isAlsoDonor);
        bob.append("skipCloningAndApplying", skipCloningAndApplying);
        bob.append("skipCloning", skipCloning);
        bob.append("skipBuildingIndexes", skipBuildingIndexes);
        bob.append("noChunksToCopy", noChunksToCopy);
        bob.append("storeOplogFetcherProgress", storeOplogFetcherProgress);
        bob.append("performVerification", performVerification);
        if (abortOptions) {
            bob.append("abortOptions", abortOptions->toBSON());
        }
        return bob.obj();
    }
};

bool shouldDataReplicationBeRunningIn(const TestOptions& testOptions, RecipientStateEnum phase) {
    if (testOptions.skipCloningAndApplying) {
        return false;
    }
    return phase == RecipientStateEnum::kCloning || phase == RecipientStateEnum::kBuildingIndex ||
        phase == RecipientStateEnum::kApplying;
}

std::vector<TestOptions> makeBasicTestOptions() {
    std::vector<TestOptions> testOptions;

    // Base case: all options false.
    // {isAlsoDonor, skipCloningAndApplying, skipCloning, skipBuildingIndexes, noChunksToCopy,
    //  storeOplogFetcherProgress, performVerification}
    testOptions.push_back({false, false, false, false, false, false, false});

    // Test each option individually set to true.

    // isAlsoDonor = true
    testOptions.push_back({true, false, false, false, false, false, false});

    // skipCloningAndApplying = true (requires noChunksToCopy = true)
    testOptions.push_back({false, true, false, false, true, false, false});

    // skipCloning = true (requires noChunksToCopy = true)
    testOptions.push_back({false, false, true, false, true, false, false});

    return testOptions;
}

std::vector<TestOptions> makeAllTestOptions() {
    std::vector<TestOptions> testOptions;

    // Helper to add test options with both performVerification values.
    auto addWithBothPerformVerificationValues = [&](TestOptions opts) {
        // Check for invalid combination.
        if ((opts.skipCloningAndApplying || opts.skipCloning) && !opts.noChunksToCopy) {
            return;
        }
        for (bool performVerification : {false, true}) {
            opts.performVerification = performVerification;
            testOptions.push_back(opts);
        }
    };

    // Base case: all options false.
    // {isAlsoDonor, skipCloningAndApplying, skipCloning, skipBuildingIndexes, noChunksToCopy,
    //  storeOplogFetcherProgress, performVerification}
    addWithBothPerformVerificationValues(
        {false, false, false, false, false, false, false /*performVerification*/});

    // Test each option individually set to true (except performVerification which is
    // tested via combinations in the helper above).

    // isAlsoDonor = true
    addWithBothPerformVerificationValues(
        {true, false, false, false, false, false, false /*performVerification*/});

    // skipCloningAndApplying = true (requires noChunksToCopy = true for valid combination)
    addWithBothPerformVerificationValues(
        {false, true, false, false, true, false, false /*performVerification*/});

    // skipCloning = true (requires noChunksToCopy = true for valid combination)
    addWithBothPerformVerificationValues(
        {false, false, true, false, true, false, false /*performVerification*/});

    // noChunksToCopy = true
    addWithBothPerformVerificationValues(
        {false, false, false, false, true, false, false /*performVerification*/});

    // storeOplogFetcherProgress = true
    addWithBothPerformVerificationValues(
        {false, false, false, false, false, true, false /*performVerification*/});

    return testOptions;
}

std::vector<TestOptions> makeTransitionValidationTestOptions() {
    std::vector<TestOptions> testOptions;
    for (bool performVerification : {false, true}) {
        testOptions.push_back(
            {.storeOplogFetcherProgress = false, .performVerification = performVerification});
        testOptions.push_back({.skipCloning = true,
                               .noChunksToCopy = true,
                               .storeOplogFetcherProgress = false,
                               .performVerification = performVerification});
        testOptions.push_back({.skipCloningAndApplying = true,
                               .noChunksToCopy = true,
                               .storeOplogFetcherProgress = false,
                               .performVerification = performVerification});
    }
    return testOptions;
}

BSONObj makeTestDocumentForInsert(int i, UUID& id) {
    return BSON("_id" << id.toBSON() << "x" << i << "y" << i);
}

BSONObj makeTestDocumentForInsert(int i) {
    auto id = UUID::gen();
    return makeTestDocumentForInsert(i, id);
}

BSONObj makeTestDocumentUpdateStatement() {
    return BSON("$inc" << BSON("x" << 1));
}

void runRandomizedLocking(OperationContext* opCtx,
                          Locker& locker,
                          const ResourceId& resId,
                          Atomic<bool>& keepRunning) {
    PseudoRandom random = PseudoRandom(123456);

    while (keepRunning.load()) {
        try {
            locker.lockGlobal(opCtx, MODE_IX);
            locker.lock(opCtx, resId, MODE_X);

            // The migrationLockAcquisitionMaxWaitMS is 500 by default. Ensure the lock is held long
            // enough to trigger the lockTimeout.
            sleepFor(Milliseconds(500 + random.nextInt32(500)));

            ASSERT(locker.unlock(resId));
            ASSERT(locker.unlockGlobal());

            sleepFor(Milliseconds(random.nextInt32(5)));
        } catch (const DBException& ex) {
            LOGV2(10568801, "Error during locking/unlocking", "error"_attr = ex.toString());
        }
    }
}

struct RecipientMetricsCommon {
    int64_t docsCopied = 0;
    int64_t bytesCopied = 0;
    int64_t oplogFetched = 0;
    int64_t oplogApplied = 0;
};

struct RecipientMetricsForDonor {
    ShardId shardId;
    RecipientMetricsCommon metrics;
};

struct TestRecipientMetrics {
public:
    void add(const RecipientMetricsForDonor& metricsForDonor) {
        _metricsTotal.docsCopied += metricsForDonor.metrics.docsCopied;
        _metricsTotal.bytesCopied += metricsForDonor.metrics.bytesCopied;
        _metricsTotal.oplogFetched += metricsForDonor.metrics.oplogFetched;
        _metricsTotal.oplogApplied += metricsForDonor.metrics.oplogApplied;
        _metricsForDonors.push_back(metricsForDonor);
    }

    const RecipientMetricsCommon& getMetricsTotal() const {
        return _metricsTotal;
    }

    const std::vector<RecipientMetricsForDonor>& getMetricsForDonors() const {
        return _metricsForDonors;
    }

private:
    RecipientMetricsCommon _metricsTotal;
    std::vector<RecipientMetricsForDonor> _metricsForDonors;
};

TestRecipientMetrics makeTestRecipientMetrics(const TestOptions& testOptions,
                                              const std::vector<DonorShardFetchTimestamp>& donors) {
    if (testOptions.noChunksToCopy) {
        return {};
    }

    ASSERT_GT(donors.size(), 1);
    TestRecipientMetrics testRecipientMetrics;

    for (unsigned long i = 0; i < donors.size(); i++) {
        if (i == 0) {
            // Make the recipient not have any documents to copy or oplog entries to fetch/apply
            // from donor0.
            continue;
        }

        RecipientMetricsForDonor metricsForDonor;
        metricsForDonor.shardId = donors[i].getShardId();

        auto bytesPerDoc = makeTestDocumentForInsert(0).objsize();
        metricsForDonor.metrics.docsCopied = i;
        metricsForDonor.metrics.bytesCopied = bytesPerDoc * metricsForDonor.metrics.docsCopied;
        metricsForDonor.metrics.oplogFetched = i * 2;
        metricsForDonor.metrics.oplogApplied = metricsForDonor.metrics.oplogFetched;

        testRecipientMetrics.add(metricsForDonor);
    }
    return testRecipientMetrics;
}

/**
 * Tests the behavior of the ReshardingRecipientService upon recovery from failover.
 */
class ReshardingRecipientServiceTest : public repl::PrimaryOnlyServiceMongoDTest {
public:
    using RecipientStateMachine = ReshardingRecipientService::RecipientStateMachine;
    using enum ExternalStateForTestImpl::ExternalFunction;

    Options makeServiceContextOptions() override {
        return repl::PrimaryOnlyServiceMongoDTest::makeServiceContextOptions()
            .useIndexBuildsCoordinator(std::make_unique<IndexBuildsCoordinatorMock>());
    }

    std::unique_ptr<repl::PrimaryOnlyService> makeService(ServiceContext* serviceContext) override {
        return std::make_unique<ReshardingRecipientServiceForTest>(serviceContext,
                                                                   _externalStateImpl);
    }

    void setUp() override {
        _externalStateImpl = std::make_shared<ExternalStateForTestImpl>();
        repl::PrimaryOnlyServiceMongoDTest::setUp();

        auto serviceContext = getServiceContext();
        auto storageMock = std::make_unique<repl::StorageInterfaceMock>();
        repl::StorageInterface::set(serviceContext, std::move(storageMock));

        _controller = std::make_shared<RecipientStateTransitionController>();
        _opObserverRegistry->addObserver(std::make_unique<OpObserverForTest>(
            _controller,
            NamespaceString::kRecipientReshardingOperationsNamespace,
            [](const ReshardingRecipientDocument& stateDoc) {
                return stateDoc.getMutableState().getState();
            }));
    }

    void tearDown() override {
        repl::PrimaryOnlyServiceMongoDTest::tearDown();
        // The following are set in some unit tests to mock mismatched index specs or collection
        // options.
        sourceCollectionIndexSpecs.clear();
        tempReshardingCollectionOptions = BSONObj();
    }


    RecipientStateTransitionController* controller() {
        return _controller.get();
    }

    ExternalStateForTestImpl* externalState() {
        return _externalStateImpl.get();
    }

    BSONObj newShardKeyPattern() {
        return BSON("newKey" << 1);
    }

    ReshardingRecipientDocument makeRecipientDocument(const TestOptions& testOptions) {
        RecipientShardContext recipientCtx;
        recipientCtx.setState(_initialRecipientState);

        ReshardingRecipientDocument doc(std::move(recipientCtx));
        doc.setDonorShards({DonorShardFetchTimestamp(ShardId{"donor1"}),
                            DonorShardFetchTimestamp(testOptions.isAlsoDonor ? recipientShardId
                                                                             : ShardId{"donor2"}),
                            DonorShardFetchTimestamp(ShardId{"donor3"})});
        doc.setMinimumOperationDurationMillis(durationCount<Milliseconds>(Milliseconds{5}));

        NamespaceString sourceNss =
            NamespaceString::createNamespaceString_forTest("sourcedb", "sourcecollection");
        auto sourceUUID = UUID::gen();
        auto commonMetadata = CommonReshardingMetadata(
            UUID::gen(),
            sourceNss,
            sourceUUID,
            resharding::constructTemporaryReshardingNss(sourceNss, sourceUUID),
            newShardKeyPattern());
        commonMetadata.setStartTime(getServiceContext()->getFastClockSource()->now());

        ForwardableOperationMetadata fom;
        fom.setVersionContext(
            VersionContext{serverGlobalParams.featureCompatibility.acquireFCVSnapshot()});
        commonMetadata.setForwardableOpMetadata(std::move(fom));

        doc.setCommonReshardingMetadata(std::move(commonMetadata));
        doc.setSkipCloningAndApplying(testOptions.skipCloningAndApplying);
        doc.setSkipCloning(testOptions.skipCloning);
        doc.setSkipBuildingIndexes(testOptions.skipBuildingIndexes);
        doc.setStoreOplogFetcherProgress(testOptions.storeOplogFetcherProgress);
        doc.setPerformVerification(testOptions.performVerification);
        return doc;
    }

    RecipientShardContext makeCoordinatorSideRecipientContext() {
        RecipientShardContext recipientContext;
        recipientContext.setState(RecipientStateEnum::kUnused);
        return recipientContext;
    }

    ReshardingCoordinatorDocument makeCoordinatorDocument(
        const ReshardingRecipientDocument& recipientDoc) {
        ReshardingCoordinatorDocument coordinatorDoc;
        coordinatorDoc.setState(CoordinatorStateEnum::kUnused);
        coordinatorDoc.setCommonReshardingMetadata(recipientDoc.getCommonReshardingMetadata());

        std::vector<DonorShardEntry> donorShards;
        std::transform(
            recipientDoc.getDonorShards().begin(),
            recipientDoc.getDonorShards().end(),
            std::back_inserter(donorShards),
            [](auto donorShard) { return DonorShardEntry{donorShard.getShardId(), {}}; });
        coordinatorDoc.setDonorShards(donorShards);

        std::vector<RecipientShardEntry> recipientShards;
        recipientShards.push_back({recipientShardId, makeCoordinatorSideRecipientContext()});
        coordinatorDoc.setRecipientShards(recipientShards);

        return coordinatorDoc;
    }

    void createSourceCollection(OperationContext* opCtx,
                                const ReshardingRecipientDocument& recipientDoc) {
        CollectionOptions options;
        options.uuid = recipientDoc.getSourceUUID();
        resharding::data_copy::ensureCollectionDropped(opCtx, recipientDoc.getSourceNss());
        resharding::data_copy::ensureCollectionExists(opCtx, recipientDoc.getSourceNss(), options);
    }

    void createTempReshardingCollection(OperationContext* opCtx,
                                        const ReshardingRecipientDocument& recipientDoc) {
        CollectionOptions options;
        options.uuid = recipientDoc.getReshardingUUID();
        resharding::data_copy::ensureCollectionDropped(opCtx, recipientDoc.getTempReshardingNss());
        resharding::data_copy::ensureCollectionExists(
            opCtx, recipientDoc.getTempReshardingNss(), options);
    }

    SharedSemiFuture<void> notifyToStartCloningUsingCmd(
        RecipientStateMachine& recipient, const ReshardingRecipientDocument& recipientDoc) {
        while (true) {
            try {
                auto recipientFields = _makeRecipientFields(recipientDoc);
                recipient.onCoordinatorStateAdvanced(
                    CoordinatorStateEnum::kCloning,
                    RecipientStateMachine::CloneDetails{
                        recipientFields.getCloneTimestamp().get(),
                        recipientFields.getApproxDocumentsToCopy().get(),
                        recipientFields.getApproxBytesToCopy().get(),
                        recipientFields.getDonorShards()});
                return recipient.awaitInCreatingCollection();
            } catch (const ExceptionFor<ErrorCodes::PrimaryOnlyServiceInitializing>&) {
                sleepmillis(100);
            }
        }
    }

    void notifyToStartCloning(OperationContext* opCtx,
                              RecipientStateMachine& recipient,
                              const ReshardingRecipientDocument& recipientDoc) {
        // The coordinator always drives cloning directly.
        auto ignore = notifyToStartCloningUsingCmd(recipient, recipientDoc);
    }

    void notifyCriticalSectionStarted(OperationContext* opCtx,
                                      RecipientStateMachine& recipient,
                                      const ReshardingRecipientDocument& recipientDoc) {
        if (recipientDoc.getSkipCloningAndApplying().value_or(false)) {
            // A recipient only explicitly waits for the critical section to start before
            // transitioning to "strict-consistency" when it skips cloning and applying.
            ASSERT_OK(recipient.awaitInApplyingOrError().getNoThrow());
            recipient.onCoordinatorStateAdvanced(CoordinatorStateEnum::kBlockingWrites);
        }
    }

    void notifyReshardingCommitting(OperationContext* opCtx,
                                    RecipientStateMachine& recipient,
                                    const ReshardingRecipientDocument& recipientDoc) {
        recipient.onCoordinatorStateAdvanced(CoordinatorStateEnum::kCommitting);
    }

    void awaitChangeStreamsMonitorStarted(OperationContext* opCtx,
                                          RecipientStateMachine& recipient,
                                          const ReshardingRecipientDocument& recipientDoc) {
        auto status = recipient.awaitChangeStreamsMonitorStartedForTest().getNoThrow(opCtx);
        if (recipientDoc.getPerformVerification() && !recipientDoc.getSkipCloningAndApplying()) {
            ASSERT_OK(status);

            if (!_noChunksToCopy) {
                // Only mock writes during the 'applying' state if the recipient has chunks to copy.
                writeToCollection(opCtx, recipientDoc, _numInserts, _numDeletes, _numUpdates);
            }
        } else {
            ASSERT_EQ(status, ErrorCodes::IllegalOperation);
        }
    }

    void awaitChangeStreamsMonitorCompleted(OperationContext* opCtx,
                                            RecipientStateMachine& recipient,
                                            const ReshardingRecipientDocument& recipientDoc) {
        auto swDocumentsDelta = recipient.awaitChangeStreamsMonitorCompleted().getNoThrow(opCtx);
        if (recipientDoc.getPerformVerification()) {
            if (recipientDoc.getSkipCloningAndApplying()) {
                // Skip-cloning recipients have no change streams monitor; they report a delta of 0.
                ASSERT_EQ(swDocumentsDelta.getValue(), 0);
                return;
            }
            ASSERT_OK(swDocumentsDelta.getStatus());

            // Verify the delta.
            int documentsDelta = getExpectedDocumentsDelta();
            ASSERT_EQ(swDocumentsDelta.getValue(), documentsDelta);

            auto persistedDoc =
                getPersistedRecipientDocument(opCtx, recipientDoc.getReshardingUUID());
            auto changeStreamsMonitorCtx = persistedDoc.getChangeStreamsMonitor();
            ASSERT(changeStreamsMonitorCtx);
            ASSERT_EQ(changeStreamsMonitorCtx->getDocumentsDelta(), documentsDelta);
        } else {
            ASSERT_EQ(swDocumentsDelta.getStatus(), ErrorCodes::IllegalOperation);
        }
    }

    void checkRecipientDocumentRemoved(OperationContext* opCtx) {
        auto recipientColl = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest(NamespaceString::kRecipientReshardingOperationsNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS);
        ASSERT_TRUE(recipientColl.exists());
        ASSERT_TRUE(recipientColl.getCollectionPtr()->isEmpty(opCtx));
    }

protected:
    // The state that makeRecipientDocument() creates documents in.
    RecipientStateEnum _initialRecipientState = RecipientStateEnum::kAwaitingFetchTimestamp;

    void setNoChunksToCopy(const TestOptions& testOptions) {
        _noChunksToCopy = testOptions.noChunksToCopy;
    }

    void insertDocuments(OperationContext* opCtx,
                         const NamespaceString nss,
                         const std::vector<BSONObj>& docs) {
        resharding::data_copy::ensureCollectionExists(opCtx, nss, CollectionOptions());
        std::vector<InsertStatement> inserts;
        for (const auto& doc : docs) {
            inserts.emplace_back(doc);
        }
        resharding::data_copy::insertBatch(opCtx, nss, inserts);
    }

    void mockCollectionClonerStateForDonor(
        OperationContext* opCtx,
        const TestOptions testOptions,
        const RecipientMetricsForDonor& testRecipientMetricsForDonor,
        const CommonReshardingMetadata& metadata,
        ReshardingMetrics& metrics) {
        auto docsCopied = testRecipientMetricsForDonor.metrics.docsCopied;
        auto bytesCopied = testRecipientMetricsForDonor.metrics.bytesCopied;

        if (docsCopied == 0) {
            ASSERT_EQ(bytesCopied, 0);
            return;
        }
        ASSERT_GT(bytesCopied, 0);

        bool storeCollectionClonerProgress = testOptions.performVerification;
        if (storeCollectionClonerProgress) {
            // Set up the cloner resume data collection. To verify that the metrics are restored
            // from the counts in this collection instead of the fast count of documents the
            // temporary collection, do not insert any documents to the temporary collection.
            ReshardingRecipientResumeDataId resumeDataId(
                {metadata.getReshardingUUID(), testRecipientMetricsForDonor.shardId});
            ReshardingRecipientResumeData resumeDataDoc(resumeDataId);
            resumeDataDoc.setDocumentsCopied(docsCopied);
            resumeDataDoc.setBytesCopied(bytesCopied);
            insertDocuments(opCtx,
                            NamespaceString::kRecipientReshardingResumeDataNamespace,
                            {resumeDataDoc.toBSON()});
        } else {
            // Set up the temporary collection.
            std::vector<BSONObj> docs;
            for (int i = 0; i < docsCopied; i++) {
                docs.push_back(makeTestDocumentForInsert(i));
            }
            insertDocuments(opCtx, metadata.getTempReshardingNss(), docs);
        }
        metrics.onDocumentsProcessed(docsCopied, bytesCopied, Milliseconds(1));
    }

    std::vector<BSONObj> makeFetchedOplogEntryDocuments(long num) {
        std::vector<BSONObj> oplogEntries;

        Timestamp timestamp{1, 1};
        for (auto i = 0; i < num; i++) {
            // Only mock the necessary fields.
            ReshardingDonorOplogId oplogId{timestamp, timestamp};
            oplogEntries.push_back(BSON("_id" << oplogId.toBSON()));
            timestamp = timestamp + 1ULL;
        }
        return oplogEntries;
    }

    void mockOplogFetcherAndApplierStateForDonor(
        OperationContext* opCtx,
        const TestOptions testOptions,
        const RecipientMetricsForDonor& testRecipientMetricsForDonor,
        const CommonReshardingMetadata& metadata,
        boost::optional<ReshardingMetrics&> metrics = boost::none) {
        auto oplogEntriesFetched = testRecipientMetricsForDonor.metrics.oplogFetched;
        auto oplogEntriesApplied = testRecipientMetricsForDonor.metrics.oplogApplied;
        ASSERT_EQ(oplogEntriesFetched, oplogEntriesApplied);

        if (oplogEntriesApplied == 0) {
            return;
        }

        auto fetchedOplogEntries = makeFetchedOplogEntryDocuments(oplogEntriesApplied);

        if (testOptions.storeOplogFetcherProgress) {
            // Set up the fetcher progress collection. To verify that the metrics are restored
            // from the counts in this collection instead of the fast count of documents the oplog
            // buffer collection, do not insert any documents to the buffer collection.
            ReshardingOplogFetcherProgress fetcherProgressDoc(
                {metadata.getReshardingUUID(), testRecipientMetricsForDonor.shardId},
                oplogEntriesApplied);
            insertDocuments(opCtx,
                            NamespaceString::kReshardingFetcherProgressNamespace,
                            {fetcherProgressDoc.toBSON()});
        } else {
            // Set up the oplog buffer collection.
            insertDocuments(opCtx,
                            resharding::getLocalOplogBufferNamespace(
                                metadata.getSourceUUID(), testRecipientMetricsForDonor.shardId),
                            fetchedOplogEntries);
        }

        // Set up the applier progress collection.
        auto donorOplogId =
            ReshardingDonorOplogId::parse(fetchedOplogEntries.back()["_id"].Obj(),
                                          IDLParserContext("ReshardingRecipientServiceTest"));
        ReshardingOplogApplierProgress applierProgressDoc(
            {metadata.getReshardingUUID(), testRecipientMetricsForDonor.shardId},
            donorOplogId,
            oplogEntriesApplied);
        insertDocuments(opCtx,
                        NamespaceString::kReshardingApplierProgressNamespace,
                        {applierProgressDoc.toBSON()});

        if (metrics) {
            metrics->onOplogEntriesFetched(oplogEntriesFetched);
            metrics->onOplogEntriesApplied(oplogEntriesApplied);
        }
    }

    void mockDataReplicationStateIfNeeded(OperationContext* opCtx,
                                          const TestOptions testOptions,
                                          const TestRecipientMetrics& testRecipientMetrics,
                                          const CommonReshardingMetadata& metadata,
                                          RecipientStateEnum prevState,
                                          ReshardingMetrics& metrics) {
        if (testOptions.skipCloningAndApplying) {
            return;
        }

        if (prevState == RecipientStateEnum::kCloning && !testOptions.skipCloning) {
            for (const auto& testMetricsForDonor : testRecipientMetrics.getMetricsForDonors()) {
                mockCollectionClonerStateForDonor(
                    opCtx, testOptions, testMetricsForDonor, metadata, metrics);
            }
        } else if (prevState == RecipientStateEnum::kApplying) {
            for (const auto& testMetricsForDonor : testRecipientMetrics.getMetricsForDonors()) {
                mockOplogFetcherAndApplierStateForDonor(
                    opCtx, testOptions, testMetricsForDonor, metadata, metrics);
            }
        }
    }

    ChangeStreamsMonitorContext createChangeStreamsMonitorContext(OperationContext* opCtx) {
        // Perform an insert to ensure the change streams monitor has a valid startAt timestamp.
        auto testNss = NamespaceString::createNamespaceString_forTest("testDb", "testColl");
        resharding::data_copy::ensureCollectionExists(opCtx, testNss, CollectionOptions());
        insertDocuments(opCtx, testNss, {makeTestDocumentForInsert(0)});

        WriteUnitOfWork wuow(opCtx);
        auto ts = repl::getNextOpTime(opCtx).getTimestamp();
        wuow.commit();

        ChangeStreamsMonitorContext changeStreams;
        changeStreams.setStartAtOperationTime(ts - 1);
        changeStreams.setDocumentsDelta(0);
        return changeStreams;
    }

    int64_t getExpectedDocumentsDelta() {
        if (_noChunksToCopy) {
            return 0;
        }
        return _numInserts - _numDeletes;
    }

    int64_t getExpectedDocumentsDeltaBytes() {
        if (_noChunksToCopy) {
            return 0;
        }
        auto objectSize = makeTestDocumentForInsert(0).objsize();
        return objectSize * _numInserts - objectSize * _numDeletes;
    }

    void checkRecipientToCopyMetrics(const TestOptions& testOptions,
                                     const ReshardingRecipientDocument& recipientDoc,
                                     const boost::optional<BSONObj>& currOp) {
        auto state = recipientDoc.getMutableState().getState();

        if (state <= RecipientStateEnum::kCloning) {
            return;
        }

        // The coordinator drives cloning and sends copy metrics according to the chunk manager,
        // which ignores the arbitrary noChunksToCopy value set in unit tests.
        auto expectedApproxDocsToCopy = approxDocumentsToCopy;
        auto expectedApproxBytesToCopy = approxBytesToCopy;

        ASSERT_EQ(*recipientDoc.getMetrics()->getApproxDocumentsToCopy(), expectedApproxDocsToCopy);
        ASSERT_EQ(*recipientDoc.getMetrics()->getApproxBytesToCopy(), expectedApproxBytesToCopy);

        if (currOp) {
            ASSERT_EQ(currOp->getField("approxDocumentsToCopy").numberLong(),
                      expectedApproxDocsToCopy);
            ASSERT_EQ(currOp->getField("approxBytesToCopy").numberLong(),
                      expectedApproxBytesToCopy);
        }
    }

    void checkRecipientDocumentMetrics(const TestOptions& testOptions,
                                       const TestRecipientMetrics& testRecipientMetrics,
                                       const ReshardingRecipientDocument& recipientDoc,
                                       const boost::optional<BSONObj>& currOp) {
        auto mutableState = recipientDoc.getMutableState();
        auto state = mutableState.getState();

        if (state < RecipientStateEnum::kApplying) {
            return;
        }

        auto expectedDocsCopied = testRecipientMetrics.getMetricsTotal().docsCopied;
        auto expectedBytesCopied = testRecipientMetrics.getMetricsTotal().bytesCopied;

        ASSERT_EQ(*recipientDoc.getMetrics()->getFinalDocumentsCopiedCount(), expectedDocsCopied);
        ASSERT_EQ(*recipientDoc.getMetrics()->getFinalBytesCopiedCount(), expectedBytesCopied);

        // There are separate metrics in the recipient doc that are shared with the coordinator doc
        // (via RecipientShardEntry/ReshardingRecipientContext).

        // The metrics below are populated upon transitioning to the "done" state.
        if (state == RecipientStateEnum::kDone) {
            // There is currently no 'documentsCopied'.
            ASSERT_EQ(*mutableState.getBytesCopied(), expectedBytesCopied);
        } else {
            ASSERT_FALSE(mutableState.getBytesCopied());
        }

        // If verification is enabled, the metrics below are populated upon transitioning to the
        // "applying" state after cloning completes and are updated as oplog entries are applied. If
        // verification is disabled, they are populated upon transitioning to the "done" state.
        if (testOptions.performVerification &&
            (state == RecipientStateEnum::kApplying ||
             state == RecipientStateEnum::kStrictConsistency)) {
            ASSERT_EQ(*mutableState.getNumDocumentsCloned(), expectedDocsCopied);
            ASSERT_EQ(*mutableState.getTotalDocumentSize(), expectedBytesCopied);
        } else if (state == RecipientStateEnum::kDone) {
            // Upon transitioning to the "done" state, 'totalDocumentSize' and 'totalNumDocuments'
            // are set to the fast count size. This test deliberately leaves the temporary
            // collection empty when testing verification so this is expected to be equal to the
            // delta.
            ASSERT_EQ(*mutableState.getTotalNumDocuments(),
                      testOptions.performVerification
                          ? getExpectedDocumentsDelta()
                          : expectedDocsCopied + getExpectedDocumentsDelta());
            ASSERT_EQ(*mutableState.getTotalDocumentSize(),
                      testOptions.performVerification
                          ? getExpectedDocumentsDeltaBytes()
                          : expectedBytesCopied + getExpectedDocumentsDeltaBytes());
        } else {
            ASSERT_FALSE(mutableState.getNumDocumentsCloned());
            ASSERT_FALSE(mutableState.getTotalNumDocuments());
            ASSERT_FALSE(mutableState.getTotalDocumentSize());
        }

        if (currOp) {
            ASSERT_EQ(currOp->getField("documentsCopied").numberLong(), expectedDocsCopied);
            ASSERT_EQ(currOp->getField("bytesCopied").numberLong(), expectedBytesCopied);
        }
    }

    void checkRecipientOplogMetrics(const TestRecipientMetrics& testRecipientMetrics,
                                    const ReshardingRecipientDocument& recipientDoc,
                                    const boost::optional<BSONObj>& currOp) {
        auto mutableState = recipientDoc.getMutableState();
        auto state = mutableState.getState();

        if (state < RecipientStateEnum::kStrictConsistency) {
            return;
        }

        auto expectedOplogFetched = testRecipientMetrics.getMetricsTotal().oplogFetched;
        auto expectedOplogApplied = testRecipientMetrics.getMetricsTotal().oplogApplied;

        // The oplog metrics in the recipient doc (in ReshardingRecipientContext) are populated upon
        // transitioning to the "done" state.
        if (state == RecipientStateEnum::kDone) {
            ASSERT_EQ(*mutableState.getOplogFetched(), expectedOplogFetched);
            ASSERT_EQ(*mutableState.getOplogApplied(), expectedOplogApplied);
        } else {
            ASSERT_FALSE(mutableState.getOplogFetched());
            ASSERT_FALSE(mutableState.getOplogApplied());
        }

        if (currOp) {
            ASSERT_EQ(currOp->getField("oplogEntriesFetched").numberLong(), expectedOplogFetched);
            ASSERT_EQ(currOp->getField("oplogEntriesApplied").numberLong(), expectedOplogApplied);
        }
    }

    void checkRecipientMetrics(const TestOptions& testOptions,
                               const TestRecipientMetrics& testRecipientMetrics,
                               const ReshardingRecipientDocument& recipientDoc,
                               const boost::optional<BSONObj>& currOp) {
        checkRecipientToCopyMetrics(testOptions, recipientDoc, currOp);
        checkRecipientDocumentMetrics(testOptions, testRecipientMetrics, recipientDoc, currOp);
        checkRecipientOplogMetrics(testRecipientMetrics, recipientDoc, currOp);
    }

    void checkCoordinatorDocumentMetrics(const TestOptions& testOptions,
                                         const TestRecipientMetrics& testRecipientMetrics,
                                         const ReshardingCoordinatorDocument& coordinatorDoc,
                                         RecipientStateEnum recipientState) {
        if (recipientState < RecipientStateEnum::kApplying) {
            return;
        }

        bool checked = false;
        for (const auto& recipientShard : coordinatorDoc.getRecipientShards()) {
            if (recipientShard.getId() == recipientShardId) {
                auto mutableState = recipientShard.getMutableState();
                auto state = mutableState.getState();

                auto expectedDocsCopied = testRecipientMetrics.getMetricsTotal().docsCopied;
                auto expectedBytesCopied = testRecipientMetrics.getMetricsTotal().bytesCopied;

                // The metrics below are populated upon transitioning to the "strict-consistency"
                // state.
                if (state >= RecipientStateEnum::kStrictConsistency) {
                    // There is currently no 'documentsCopied'.
                    ASSERT_EQ(*mutableState.getBytesCopied(), expectedBytesCopied);
                } else {
                    ASSERT_FALSE(mutableState.getBytesCopied());
                }

                // If verification is enabled, the metrics below are populated upon transitioning to
                // the "applying" state after cloning completes and are updated upon transitioning
                // to the "strict-consistency" state. If verification is disabled, they are
                // populated upon transitioning to the "strict-consistency" state.
                if (testOptions.performVerification && state == RecipientStateEnum::kApplying) {
                    ASSERT_EQ(*mutableState.getNumDocumentsCloned(), expectedDocsCopied);
                    ASSERT_EQ(*mutableState.getTotalDocumentSize(), expectedBytesCopied);
                } else if (state >= RecipientStateEnum::kStrictConsistency) {
                    if (testOptions.performVerification) {
                        // numDocumentsCloned is only populated when verification is enabled
                        // (set during _transitionToApplying). The delta from change streams is
                        // not included; that is tracked in documentsFinal on the coordinator.
                        ASSERT_EQ(*mutableState.getNumDocumentsCloned(), expectedDocsCopied);
                    } else {
                        ASSERT_FALSE(mutableState.getNumDocumentsCloned());
                    }

                    // 'totalNumDocuments' and 'totalDocumentSize' are fast counts set by
                    // _updateContextMetrics. This test deliberately leaves the temp collection
                    // empty when testing verification (resume-data path), so the value equals the
                    // delta bytes contributed by the in-test writes.
                    ASSERT_EQ(*mutableState.getTotalNumDocuments(),
                              testOptions.performVerification
                                  ? getExpectedDocumentsDelta()
                                  : expectedDocsCopied + getExpectedDocumentsDelta());
                    ASSERT_EQ(*mutableState.getTotalDocumentSize(),
                              testOptions.performVerification
                                  ? getExpectedDocumentsDeltaBytes()
                                  : expectedBytesCopied + getExpectedDocumentsDeltaBytes());
                } else {
                    ASSERT_FALSE(mutableState.getNumDocumentsCloned());
                    ASSERT_FALSE(mutableState.getTotalNumDocuments());
                    ASSERT_FALSE(mutableState.getTotalDocumentSize());
                }
                checked = true;
                break;
            }
        }
        ASSERT(checked);
    }

    void checkCoordinatorOplogMetrics(const TestRecipientMetrics& testRecipientMetrics,
                                      const ReshardingCoordinatorDocument& coordinatorDoc,
                                      RecipientStateEnum recipientState) {
        if (recipientState < RecipientStateEnum::kStrictConsistency) {
            return;
        }

        auto expectedOplogFetched = testRecipientMetrics.getMetricsTotal().oplogFetched;
        auto expectedOplogApplied = testRecipientMetrics.getMetricsTotal().oplogApplied;

        bool checked = false;
        for (const auto& recipientShard : coordinatorDoc.getRecipientShards()) {
            if (recipientShard.getId() == recipientShardId) {
                auto mutableState = recipientShard.getMutableState();
                ASSERT_EQ(*mutableState.getOplogFetched(), expectedOplogFetched);
                ASSERT_EQ(*mutableState.getOplogApplied(), expectedOplogApplied);

                checked = true;
                break;
            }
        }
        ASSERT(checked);
    }

    void checkCoordinatorMetrics(const TestOptions& testOptions,
                                 const TestRecipientMetrics& testRecipientMetrics,
                                 const ReshardingCoordinatorDocument& coordinatorDoc,
                                 RecipientStateEnum recipientState) {
        checkCoordinatorDocumentMetrics(
            testOptions, testRecipientMetrics, coordinatorDoc, recipientState);
        checkCoordinatorOplogMetrics(testRecipientMetrics, coordinatorDoc, recipientState);
    }

    void writeToCollection(OperationContext* opCtx,
                           const ReshardingRecipientDocument& recipientDoc,
                           int numInserts,
                           int numDeletes,
                           int numUpdates) {
        resharding::data_copy::ensureCollectionExists(
            opCtx, recipientDoc.getTempReshardingNss(), CollectionOptions());
        ASSERT(numInserts >= numUpdates);
        ASSERT(numInserts >= numDeletes);

        DBDirectClient client(opCtx);

        std::vector<UUID> idsInserted;
        idsInserted.reserve(numInserts);

        for (int i = 0; i < numInserts; i++) {
            auto id = UUID::gen();
            auto doc = makeTestDocumentForInsert(i, id);
            client.insert(recipientDoc.getTempReshardingNss(), doc);
            idsInserted.emplace_back(id);
        }

        for (int i = 0; i < numUpdates; i++) {
            client.update(recipientDoc.getTempReshardingNss(),
                          BSON("_id" << idsInserted[i].toBSON()),
                          makeTestDocumentUpdateStatement(),
                          false,
                          false);
        }

        for (int i = 0; i < numDeletes; i++) {
            client.remove(
                recipientDoc.getTempReshardingNss(), BSON("_id" << idsInserted[i].toBSON()), false);
        }
    }

    void runUnrecoverableErrorTest(const TestOptions& testOptions,
                                   RecipientStateEnum state,
                                   ExternalStateForTestImpl::ExternalFunction errorFunction) {
        externalState()->throwUnrecoverableErrorIn(state, errorFunction);

        auto opCtx = makeOperationContext();
        auto doc = makeRecipientDocument(testOptions);
        if (testOptions.isAlsoDonor) {
            createSourceCollection(opCtx.get(), doc);
        }

        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());
        notifyToStartCloning(opCtx.get(), *recipient, doc);
        if ((state == RecipientStateEnum::kCloning || state == RecipientStateEnum::kApplying) &&
            testOptions.skipCloningAndApplying) {
            // If skipCloningAndApplying is enabled and the mock error is in the 'cloning' or
            // 'applying' state, the resharding operation will still run to completion.
            notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);
        }
        ASSERT_OK(recipient->awaitInStrictConsistencyOrError().getNoThrow());

        auto persistedDoc = getPersistedRecipientDocument(opCtx.get(), doc.getReshardingUUID());
        if ((state == RecipientStateEnum::kCloning || state == RecipientStateEnum::kApplying) &&
            testOptions.skipCloningAndApplying) {
            // If skipCloningAndApplying is enabled and the mock error is in the 'cloning' or
            // 'applying' state, the resharding operation will still run to completion.
            ASSERT_EQ(persistedDoc.getMutableState().getState(),
                      RecipientStateEnum::kStrictConsistency);
        } else if (state == RecipientStateEnum::kCloning && testOptions.skipCloning) {
            // If skipCloning is enabled and the mock error is in the 'cloning', the resharding
            // operation will still get past the cloning state.
            ASSERT_NE(persistedDoc.getMutableState().getState(), RecipientStateEnum::kCloning);
        } else {
            ASSERT_EQ(persistedDoc.getMutableState().getState(), RecipientStateEnum::kError);
            auto abortReason = persistedDoc.getMutableState().getAbortReason();
            ASSERT(abortReason);
            ASSERT_EQ(abortReason->getIntField("code"), ErrorCodes::InternalError);
        }

        recipient->abort(false);
        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
        checkRecipientDocumentRemoved(opCtx.get());
    }

private:
    TypeCollectionRecipientFields _makeRecipientFields(
        const ReshardingRecipientDocument& recipientDoc) {
        TypeCollectionRecipientFields recipientFields{
            recipientDoc.getDonorShards(),
            recipientDoc.getSourceUUID(),
            recipientDoc.getSourceNss(),
            recipientDoc.getMinimumOperationDurationMillis()};

        auto donorShards = recipientFields.getDonorShards();
        for (unsigned i = 0; i < donorShards.size(); ++i) {
            auto minFetchTimestamp = Timestamp{10 + i, i};
            donorShards[i].setMinFetchTimestamp(minFetchTimestamp);
            recipientFields.setCloneTimestamp(minFetchTimestamp);
        }
        recipientFields.setDonorShards(std::move(donorShards));

        ReshardingApproxCopySize approxCopySize;
        approxCopySize.setApproxBytesToCopy(approxBytesToCopy);
        approxCopySize.setApproxDocumentsToCopy(approxDocumentsToCopy);
        recipientFields.setReshardingApproxCopySizeStruct(std::move(approxCopySize));

        return recipientFields;
    }

    std::shared_ptr<RecipientStateTransitionController> _controller;
    std::shared_ptr<ExternalStateForTestImpl> _externalStateImpl;

    boost::optional<bool> _noChunksToCopy;

    // The number of default writes.
    const int64_t _numInserts = 5;
    const int64_t _numUpdates = 1;
    const int64_t _numDeletes = 2;

    // Set the batch size 1 to test multi-batch processing in unit tests with multiple events.
    unittest::ServerParameterGuard _batchSize{
        "reshardingVerificationChangeStreamsEventsBatchSizeLimit", 1};

    unittest::ServerParameterGuard _validationsFeatureFlag{
        "featureFlagReshardingPrePostConditionsValidations", true};
    unittest::ServerParameterGuard _validationsServerParameter{
        "reshardingPerformPrePostConditionValidations", true};
};

TEST_F(ReshardingRecipientServiceTest, CanTransitionThroughEachStateToCompletion) {
    for (const auto& testOptions : makeTransitionValidationTestOptions()) {
        LOGV2(5551105,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        auto removeRecipientDocFailpoint =
            globalFailPointRegistry().find("removeRecipientDocFailpoint");
        auto timesEnteredFailPoint = removeRecipientDocFailpoint->setMode(FailPoint::alwaysOn);
        auto doc = makeRecipientDocument(testOptions);
        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                          RecipientStateEnum::kStrictConsistency};

        notifyToStartCloning(opCtx.get(), *recipient, doc);
        awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
        notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

        stateTransitionsGuard.wait(RecipientStateEnum::kStrictConsistency);
        stateTransitionsGuard.unset(RecipientStateEnum::kStrictConsistency);

        awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
        notifyReshardingCommitting(opCtx.get(), *recipient, doc);

        removeRecipientDocFailpoint->waitForTimesEntered(timesEnteredFailPoint + 1);

        // Search metrics in the state document and verify they are valid and the same as the
        // ones in memory.
        auto persistedDoc = getPersistedRecipientDocument(opCtx.get(), doc.getReshardingUUID());

        Date_t copyBegin = recipient->getMetrics()
                               .getStartFor(ReshardingMetrics::TimedPhase::kCloning)
                               .value_or(Date_t::min());
        Date_t copyEnd = recipient->getMetrics()
                             .getEndFor(ReshardingMetrics::TimedPhase::kCloning)
                             .value_or(Date_t::min());
        Date_t buildIndexBegin = recipient->getMetrics()
                                     .getStartFor(ReshardingMetrics::TimedPhase::kBuildingIndex)
                                     .value_or(Date_t::min());
        Date_t buildIndexEnd = recipient->getMetrics()
                                   .getEndFor(ReshardingMetrics::TimedPhase::kBuildingIndex)
                                   .value_or(Date_t::min());
        Date_t applyBegin = recipient->getMetrics()
                                .getStartFor(ReshardingMetrics::TimedPhase::kApplying)
                                .value_or(Date_t::min());
        Date_t applyEnd = recipient->getMetrics()
                              .getEndFor(ReshardingMetrics::TimedPhase::kApplying)
                              .value_or(Date_t::min());

        auto copyBeginDoc = persistedDoc.getMetrics()->getDocumentCopy()->getStart();
        auto copyEndDoc = persistedDoc.getMetrics()->getDocumentCopy()->getStop();
        auto buildIndexBeginDoc = persistedDoc.getMetrics()->getIndexBuildTime()->getStart();
        auto buildIndexEndDoc = persistedDoc.getMetrics()->getIndexBuildTime()->getStop();
        auto applyBeginDoc = persistedDoc.getMetrics()->getOplogApplication()->getStart();
        auto applyEndDoc = persistedDoc.getMetrics()->getOplogApplication()->getStop();

        ASSERT_NE(copyBegin, Date_t::min());
        ASSERT_NE(copyEnd, Date_t::min());
        ASSERT_NE(buildIndexBegin, Date_t::min());
        ASSERT_NE(buildIndexEnd, Date_t::min());
        ASSERT_NE(applyBegin, Date_t::min());
        ASSERT_NE(applyEnd, Date_t::min());
        ASSERT_LTE(copyBegin, copyEnd);
        ASSERT_LTE(buildIndexBegin, buildIndexEnd);
        ASSERT_LTE(applyBegin, applyEnd);

        ASSERT_TRUE(copyBeginDoc.has_value());
        ASSERT_EQ(copyBegin, copyBeginDoc.get());

        ASSERT_TRUE(copyEndDoc.has_value());
        ASSERT_EQ(copyEnd, copyEndDoc.get());

        ASSERT_TRUE(buildIndexBeginDoc.has_value());
        ASSERT_EQ(buildIndexBegin, buildIndexBeginDoc.get());

        ASSERT_TRUE(buildIndexEndDoc.has_value());
        ASSERT_EQ(buildIndexEnd, buildIndexEndDoc.get());

        ASSERT_TRUE(applyBeginDoc.has_value());
        ASSERT_EQ(applyBegin, applyBeginDoc.get());

        ASSERT_TRUE(applyEndDoc.has_value());
        ASSERT_EQ(applyEnd, applyEndDoc.get());

        removeRecipientDocFailpoint->setMode(FailPoint::off);
        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
        checkRecipientDocumentRemoved(opCtx.get());
    }
}

TEST_F(ReshardingRecipientServiceTest, StepDownStepUpEachTransition) {
    const std::vector<RecipientStateEnum> recipientStates{RecipientStateEnum::kCreatingCollection,
                                                          RecipientStateEnum::kCloning,
                                                          RecipientStateEnum::kBuildingIndex,
                                                          RecipientStateEnum::kApplying,
                                                          RecipientStateEnum::kStrictConsistency,
                                                          RecipientStateEnum::kDone};
    for (const auto& testOptions : makeTransitionValidationTestOptions()) {
        LOGV2(5551106,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        PauseDuringStateTransitions stateTransitionsGuard{controller(), recipientStates};
        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());
        auto opCtx = makeOperationContext();
        auto prevState = RecipientStateEnum::kUnused;

        for (const auto state : recipientStates) {

            auto recipient = [&] {
                if (prevState == RecipientStateEnum::kUnused) {
                    if (testOptions.isAlsoDonor) {
                        createSourceCollection(opCtx.get(), doc);
                    }

                    RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
                    return RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());
                } else {
                    auto [maybeRecipient, isPausedOrShutdown] =
                        RecipientStateMachine::lookup(opCtx.get(), _service, instanceId);
                    ASSERT_TRUE(maybeRecipient);
                    ASSERT_FALSE(isPausedOrShutdown);

                    // Allow the transition to prevState to succeed on this primary-only service
                    // instance.
                    stateTransitionsGuard.unset(prevState);
                    return *maybeRecipient;
                }
            }();

            if (prevState != RecipientStateEnum::kUnused) {
                // Allow the transition to prevState to succeed on this primary-only service
                // instance.
                stateTransitionsGuard.unset(prevState);
            }

            // Signal the coordinator's earliest state that allows the recipient's transition
            // into 'state' to be valid. This mimics the real system where, upon step up, the
            // new RecipientStateMachine instance gets refreshed with the coordinator's most
            // recent state.
            switch (state) {
                case RecipientStateEnum::kCreatingCollection:
                case RecipientStateEnum::kCloning: {
                    notifyToStartCloning(opCtx.get(), *recipient, doc);
                    break;
                }
                case RecipientStateEnum::kStrictConsistency: {
                    awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
                    notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);
                    break;
                }
                case RecipientStateEnum::kDone: {
                    awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
                    notifyReshardingCommitting(opCtx.get(), *recipient, doc);
                    break;
                }
                default:
                    break;
            }

            // Step down before the transition to state can complete.
            stateTransitionsGuard.wait(state);
            stepDown();

            ASSERT_EQ(recipient->getCompletionFuture().getNoThrow(),
                      ErrorCodes::InterruptedDueToReplStateChange);

            recipient.reset();
            stepUp(opCtx.get());

            if (shouldDataReplicationBeRunningIn(testOptions, prevState)) {
                stateTransitionsGuard.wait(state);
                ASSERT_TRUE(externalState()->isDataReplicationRunning());
            }

            prevState = state;
        }

        // Finally complete the operation and ensure its success.
        auto [maybeRecipient, isPausedOrShutdown] =
            RecipientStateMachine::lookup(opCtx.get(), _service, instanceId);
        ASSERT_TRUE(maybeRecipient);
        ASSERT_FALSE(isPausedOrShutdown);

        auto recipient = *maybeRecipient;

        stateTransitionsGuard.unset(RecipientStateEnum::kDone);
        notifyReshardingCommitting(opCtx.get(), *recipient, doc);
        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
        checkRecipientDocumentRemoved(opCtx.get());
    }
}

TEST_F(ReshardingRecipientServiceTest, ReportForCurrentOpAfterCompletion) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(9297801,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        const auto recipientState = RecipientStateEnum::kCreatingCollection;

        PauseDuringStateTransitions stateTransitionsGuard{controller(), recipientState};
        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());
        auto opCtx = makeOperationContext();

        auto recipient = [&] {
            RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
            return RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());
        }();

        notifyToStartCloning(opCtx.get(), *recipient, doc);

        // Step down before the transition to state can complete.
        stateTransitionsGuard.wait(recipientState);
        stepDown();
        stateTransitionsGuard.unset(recipientState);

        // At this point, the resharding metrics will have been unregistered from the cumulative
        // metrics
        ASSERT_EQ(recipient->getCompletionFuture().getNoThrow(),
                  ErrorCodes::InterruptedDueToReplStateChange);

        // Now call step up. The old recipient object has not yet been destroyed because we
        // still hold a shared pointer to it ('recipient') - this can happen in production after
        // a failover if a state machine is slow to clean up.
        stepUp(opCtx.get());

        // Assert that the old recipient object will return a currentOp report, because the
        // resharding metrics still exist on the coordinator object itelf.
        ASSERT(recipient->reportForCurrentOp(
            MongoProcessInterface::CurrentOpConnectionsMode::kExcludeIdle,
            MongoProcessInterface::CurrentOpSessionsMode::kIncludeIdle));

        // Ensure the new recipient started up successfully (and thus, registered new resharding
        // metrics), despite the "zombie" state machine still existing.
        auto [maybeRecipient, isPausedOrShutdown] =
            RecipientStateMachine::lookup(opCtx.get(), _service, instanceId);
        ASSERT_TRUE(maybeRecipient);
        ASSERT_FALSE(isPausedOrShutdown);
        auto newRecipient = *maybeRecipient;
        ASSERT_NE(recipient, newRecipient);

        // No need to finish the resharding op, so we just cancel the op.
        newRecipient->abort(false);
        ASSERT_OK(newRecipient->getCompletionFuture().getNoThrow());
    }
}

TEST_F(ReshardingRecipientServiceTest, OpCtxKilledWhileRestoringMetrics) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(5992701,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        // Initialize recipient.
        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());
        auto opCtx = makeOperationContext();
        if (testOptions.isAlsoDonor) {
            createSourceCollection(opCtx.get(), doc);
        }
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        // In order to restore metrics, metrics need to exist in the first place, so put the
        // recipient in the cloning state, then step down.
        PauseDuringStateTransitions stateTransitionsGuard{
            controller(), {RecipientStateEnum::kCloning, RecipientStateEnum::kStrictConsistency}};

        notifyToStartCloning(opCtx.get(), *recipient, doc);
        stateTransitionsGuard.wait(RecipientStateEnum::kCloning);
        stepDown();
        stateTransitionsGuard.unset(RecipientStateEnum::kCloning);
        recipient.reset();

        // Enable failpoint and step up.
        auto fp = globalFailPointRegistry().find("reshardingOpCtxKilledWhileRestoringMetrics");
        fp->setMode(FailPoint::nTimes, 1);
        stepUp(opCtx.get());

        // After the failpoint is disabled, the operation should succeed.
        auto [maybeRecipient, isPausedOrShutdown] =
            RecipientStateMachine::lookup(opCtx.get(), _service, instanceId);
        ASSERT_TRUE(maybeRecipient);
        ASSERT_FALSE(isPausedOrShutdown);
        recipient = *maybeRecipient;

        awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
        notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

        stateTransitionsGuard.wait(RecipientStateEnum::kStrictConsistency);
        stateTransitionsGuard.unset(RecipientStateEnum::kStrictConsistency);

        awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
        notifyReshardingCommitting(opCtx.get(), *recipient, doc);
        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
        checkRecipientDocumentRemoved(opCtx.get());
    }
}

using ReshardingRecipientServiceTestDeathTest = ReshardingRecipientServiceTest;
DEATH_TEST_REGEX_F(ReshardingRecipientServiceTestDeathTest, CommitFn, "4457001.*tripwire") {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(9297802,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        auto doc = makeRecipientDocument(testOptions);
        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        ASSERT_THROWS_CODE(
            recipient->commit(), DBException, ErrorCodes::ReshardCollectionInProgress);

        notifyToStartCloning(opCtx.get(), *recipient, doc);
        awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
        notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

        recipient->awaitInStrictConsistencyOrError().get();
        recipient->commit();

        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    }
}

TEST_F(ReshardingRecipientServiceTest, DropsTemporaryReshardingCollectionOnAbort) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(11543200,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);

        boost::optional<PauseDuringStateTransitions> stateTransitionsGuard;
        stateTransitionsGuard.emplace(controller(), RecipientStateEnum::kCloning);

        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();

        if (testOptions.isAlsoDonor) {
            createSourceCollection(opCtx.get(), doc);
        }

        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartCloning(opCtx.get(), *recipient, doc);

        // Wait until cloning starts to ensure temp collection exists.
        stateTransitionsGuard->wait(RecipientStateEnum::kCloning);
        recipient->abort(false);

        stateTransitionsGuard.reset();

        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
        checkRecipientDocumentRemoved(opCtx.get());

        if (testOptions.isAlsoDonor) {
            // Verify original collection still exists after aborting.
            auto coll =
                acquireCollection(opCtx.get(),
                                  CollectionAcquisitionRequest(
                                      doc.getSourceNss(),
                                      PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                      repl::ReadConcernArgs::get(opCtx.get()),
                                      AcquisitionPrerequisites::kRead),
                                  MODE_IS);
            ASSERT_TRUE(coll.exists());
            ASSERT_EQ(coll.uuid(), doc.getSourceUUID());
        }

        // Verify the temporary collection no longer exists.
        {
            auto coll =
                acquireCollection(opCtx.get(),
                                  CollectionAcquisitionRequest(
                                      doc.getTempReshardingNss(),
                                      PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                      repl::ReadConcernArgs::get(opCtx.get()),
                                      AcquisitionPrerequisites::kRead),
                                  MODE_IS);
            ASSERT_FALSE(coll.exists());
        }
    }
}

TEST_F(ReshardingRecipientServiceTest, DropsTemporaryReshardingCollectionOnAbortWithFailover) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(5551107,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);

        auto cleanupFp = globalFailPointRegistry().find("reshardingPauseRecipientBeforeCleanup");
        auto cleanupFpTimesEntered = cleanupFp->setMode(FailPoint::alwaysOn);

        boost::optional<PauseDuringStateTransitions> stateTransitionsGuard;
        stateTransitionsGuard.emplace(controller(), RecipientStateEnum::kCloning);

        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();

        if (testOptions.isAlsoDonor) {
            createSourceCollection(opCtx.get(), doc);
        }

        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartCloning(opCtx.get(), *recipient, doc);

        // Wait until cloning starts to ensure temp collection exists.
        stateTransitionsGuard->wait(RecipientStateEnum::kCloning);
        recipient->abort(false);
        stateTransitionsGuard.reset();

        cleanupFp->waitForTimesEntered(cleanupFpTimesEntered + 1);
        stepDown();
        cleanupFp->setMode(FailPoint::off);

        ASSERT_EQ(recipient->getCompletionFuture().getNoThrow(),
                  ErrorCodes::InterruptedDueToReplStateChange);

        recipient.reset();
        stepUp(opCtx.get());

        auto [maybeRecipient, isPausedOrShutdown] =
            RecipientStateMachine::lookup(opCtx.get(), _service, instanceId);
        ASSERT_TRUE(maybeRecipient);
        ASSERT_FALSE(isPausedOrShutdown);
        recipient = *maybeRecipient;
        recipient->abort(false);

        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
        checkRecipientDocumentRemoved(opCtx.get());

        if (testOptions.isAlsoDonor) {
            // Verify original collection still exists after aborting.
            auto coll =
                acquireCollection(opCtx.get(),
                                  CollectionAcquisitionRequest(
                                      doc.getSourceNss(),
                                      PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                      repl::ReadConcernArgs::get(opCtx.get()),
                                      AcquisitionPrerequisites::kRead),
                                  MODE_IS);
            ASSERT_TRUE(coll.exists());
            ASSERT_EQ(coll.uuid(), doc.getSourceUUID());
        }

        // Verify the temporary collection no longer exists.
        {
            auto coll =
                acquireCollection(opCtx.get(),
                                  CollectionAcquisitionRequest(
                                      doc.getTempReshardingNss(),
                                      PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                      repl::ReadConcernArgs::get(opCtx.get()),
                                      AcquisitionPrerequisites::kRead),
                                  MODE_IS);
            ASSERT_FALSE(coll.exists());
        }
    }
}

TEST_F(ReshardingRecipientServiceTest, RenamesTemporaryReshardingCollectionWhenDone) {
    // The temporary collection is renamed by the donor service when the shard is also a donor. Only
    // on non-donor shards will the recipient service rename the temporary collection.
    bool isAlsoDonor = false;

    for (bool skipCloningAndApplying : {false, true}) {
        for (bool skipCloning : {false, true}) {
            LOGV2(9297803,
                  "Running case",
                  "test"_attr = unittest::getTestName(),
                  "skipCloningAndApplying"_attr = skipCloningAndApplying,
                  "skipCloning"_attr = skipCloning);
            PauseDuringStateTransitions stateTransitionsGuard{
                controller(),
                {RecipientStateEnum::kApplying, RecipientStateEnum::kStrictConsistency}};

            auto doc = makeRecipientDocument({isAlsoDonor, skipCloningAndApplying, skipCloning});
            auto opCtx = makeOperationContext();
            RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
            auto recipient =
                RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

            notifyToStartCloning(opCtx.get(), *recipient, doc);

            // Wait to check the temporary collection has been created.
            stateTransitionsGuard.wait(RecipientStateEnum::kApplying);
            {
                // Check the temporary collection exists but is not yet renamed.
                auto coll =
                    acquireCollection(opCtx.get(),
                                      CollectionAcquisitionRequest(
                                          doc.getTempReshardingNss(),
                                          PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                          repl::ReadConcernArgs::get(opCtx.get()),
                                          AcquisitionPrerequisites::kRead),
                                      MODE_IS);
                ASSERT_TRUE(coll.exists());
                ASSERT_EQ(coll.uuid(), doc.getReshardingUUID());
            }
            stateTransitionsGuard.unset(RecipientStateEnum::kApplying);

            awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
            notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

            stateTransitionsGuard.wait(RecipientStateEnum::kStrictConsistency);
            stateTransitionsGuard.unset(RecipientStateEnum::kStrictConsistency);

            awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
            notifyReshardingCommitting(opCtx.get(), *recipient, doc);

            ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
            checkRecipientDocumentRemoved(opCtx.get());

            {
                // Ensure the temporary collection was renamed.
                auto coll =
                    acquireCollection(opCtx.get(),
                                      CollectionAcquisitionRequest(
                                          doc.getSourceNss(),
                                          PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                          repl::ReadConcernArgs::get(opCtx.get()),
                                          AcquisitionPrerequisites::kRead),
                                      MODE_IS);
                ASSERT_TRUE(coll.exists());
                ASSERT_EQ(coll.uuid(), doc.getReshardingUUID());
            }
        }
    }
}

TEST_F(ReshardingRecipientServiceTest, WritesNoopOplogEntryOnReshardDoneCatchUp) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(9297804,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        PauseDuringStateTransitions stateTransitionsGuard{
            controller(), {RecipientStateEnum::kStrictConsistency, RecipientStateEnum::kDone}};

        auto doc = makeRecipientDocument(testOptions);
        auto opCtx = makeOperationContext();
        auto rawOpCtx = opCtx.get();
        RecipientStateMachine::insertStateDocument(rawOpCtx, doc);
        auto recipient = RecipientStateMachine::getOrCreate(rawOpCtx, _service, doc.toBSON());

        notifyToStartCloning(rawOpCtx, *recipient, doc);
        awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
        notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

        stateTransitionsGuard.wait(RecipientStateEnum::kStrictConsistency);
        stateTransitionsGuard.unset(RecipientStateEnum::kStrictConsistency);

        awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
        notifyReshardingCommitting(opCtx.get(), *recipient, doc);

        stateTransitionsGuard.wait(RecipientStateEnum::kDone);

        stepDown();
        stateTransitionsGuard.unset(RecipientStateEnum::kDone);
        ASSERT_EQ(recipient->getCompletionFuture().getNoThrow(),
                  ErrorCodes::InterruptedDueToReplStateChange);

        NamespaceString sourceNss =
            resharding::constructTemporaryReshardingNss(doc.getSourceNss(), doc.getSourceUUID());
        repl::OplogEntry op = findSingleReshardDoneCatchUpOplogEntry(opCtx.get(), sourceNss);

        ReshardDoneCatchUpChangeEventO2Field expectedChangeEvent{sourceNss,
                                                                 doc.getReshardingUUID()};
        auto receivedChangeEvent = ReshardDoneCatchUpChangeEventO2Field::parse(
            *op.getObject2(), IDLParserContext("ReshardDoneCatchUpChangeEventO2Field"));

        ASSERT_EQ(idl::serialize(op.getOpType()), idl::serialize(repl::OpTypeEnum::kNoop))
            << op.getEntry();
        ASSERT_EQ(*op.getUuid(), doc.getReshardingUUID()) << op.getEntry();
        ASSERT_EQ(op.getObject()["msg"].type(), BSONType::string) << op.getEntry();
        ASSERT_TRUE(receivedChangeEvent == expectedChangeEvent);
        ASSERT_TRUE(op.getFromMigrate());
        ASSERT_FALSE(bool(op.getDestinedRecipient())) << op.getEntry();

        stepUp(opCtx.get());
    }
}

TEST_F(ReshardingRecipientServiceTest, WritesNoopOplogEntryOnRecoveryInStrictConsistency) {
    // performVerification=true enables the change streams monitor path where resharding hangs due
    // to a missing recipient oplog
    TestOptions testOptions{.isAlsoDonor = false, .performVerification = true};

    // Ensure the ReshardDoneCatchUpChangeEventO2Field entry is absent from the oplog
    auto skipOplogWriteFp =
        globalFailPointRegistry().find("reshardingSkipWriteStrictConsistencyOplog");
    auto timesEnteredFp = skipOplogWriteFp->setMode(FailPoint::alwaysOn);

    auto doc = makeRecipientDocument(testOptions);
    auto instanceId =
        BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());
    auto opCtx = makeOperationContext();
    auto rawOpCtx = opCtx.get();

    RecipientStateMachine::insertStateDocument(rawOpCtx, doc);
    auto recipient = RecipientStateMachine::getOrCreate(rawOpCtx, _service, doc.toBSON());

    notifyToStartCloning(rawOpCtx, *recipient, doc);
    awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
    notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

    // Wait for the failpoint to be entered — this proves kStrictConsistency was persisted
    // and the oplog write was skipped.
    skipOplogWriteFp->waitForTimesEntered(timesEnteredFp + 1);
    stepDown();
    skipOplogWriteFp->setMode(FailPoint::off);
    ASSERT_EQ(recipient->getCompletionFuture().getNoThrow(),
              ErrorCodes::InterruptedDueToReplStateChange);
    recipient.reset();

    stepUp(opCtx.get());

    // Look up the recovered instance. On recovery, the oplog is written and the CSM can complete.
    auto [maybeRecipient, isPausedOrShutdown] =
        RecipientStateMachine::lookup(opCtx.get(), _service, instanceId);
    ASSERT_TRUE(maybeRecipient);
    ASSERT_FALSE(isPausedOrShutdown);
    recipient = *maybeRecipient;

    awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
    notifyReshardingCommitting(opCtx.get(), *recipient, doc);
    ASSERT_OK(recipient->getCompletionFuture().getNoThrow());

    // Confirm the noop oplog entry was written during recovery.
    // This test deterministically tests the recovery workflow so only a single oplog is expected.
    // _writeStrictConsistencyOplog checks for an existing entry before writing to prevent
    // duplicates on recovery.
    NamespaceString sourceNss =
        resharding::constructTemporaryReshardingNss(doc.getSourceNss(), doc.getSourceUUID());
    findSingleReshardDoneCatchUpOplogEntry(opCtx.get(), sourceNss);
}

TEST_F(ReshardingRecipientServiceTest, SkipsDuplicateOplogEntryOnRecoveryInStrictConsistency) {
    // Verify that if the ReshardDoneCatchUp oplog entry was already written on the normal path,
    // a recovery in kStrictConsistency does not write a duplicate.
    TestOptions testOptions{.isAlsoDonor = false, .performVerification = true};

    PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                      RecipientStateEnum::kStrictConsistency};

    auto doc = makeRecipientDocument(testOptions);
    auto instanceId =
        BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());
    auto opCtx = makeOperationContext();
    auto rawOpCtx = opCtx.get();

    RecipientStateMachine::insertStateDocument(rawOpCtx, doc);
    auto recipient = RecipientStateMachine::getOrCreate(rawOpCtx, _service, doc.toBSON());

    notifyToStartCloning(rawOpCtx, *recipient, doc);
    awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
    notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

    // Wait for state transition to ensure writeToCollection documents are written
    stateTransitionsGuard.wait(RecipientStateEnum::kStrictConsistency);
    stateTransitionsGuard.unset(RecipientStateEnum::kStrictConsistency);

    // Wait for the change streams monitor to complete — this proves the oplog entry was written
    // on the normal path.
    awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);

    // Step down while still in kStrictConsistency. On step-up, the recovered instance enters
    // the recovery branch that calls _writeStrictConsistencyOplog.
    stepDown();
    ASSERT_EQ(recipient->getCompletionFuture().getNoThrow(),
              ErrorCodes::InterruptedDueToReplStateChange);
    recipient.reset();

    stepUp(opCtx.get());

    auto [maybeRecipient, isPausedOrShutdown] =
        RecipientStateMachine::lookup(opCtx.get(), _service, instanceId);
    ASSERT_TRUE(maybeRecipient);
    ASSERT_FALSE(isPausedOrShutdown);
    recipient = *maybeRecipient;

    notifyReshardingCommitting(opCtx.get(), *recipient, doc);
    ASSERT_OK(recipient->getCompletionFuture().getNoThrow());

    // Confirm that exactly one oplog entry exists — the recovery path detected the existing
    // entry and skipped the duplicate write.
    NamespaceString sourceNss =
        resharding::constructTemporaryReshardingNss(doc.getSourceNss(), doc.getSourceUUID());
    findSingleReshardDoneCatchUpOplogEntry(rawOpCtx, sourceNss);
}

TEST_F(ReshardingRecipientServiceTest, WritesNoopOplogEntryForImplicitShardCollection) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(9297805,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        PauseDuringStateTransitions stateTransitionsGuard{
            controller(), {RecipientStateEnum::kStrictConsistency, RecipientStateEnum::kDone}};

        auto doc = makeRecipientDocument(testOptions);
        auto opCtx = makeOperationContext();
        auto rawOpCtx = opCtx.get();
        RecipientStateMachine::insertStateDocument(rawOpCtx, doc);
        auto recipient = RecipientStateMachine::getOrCreate(rawOpCtx, _service, doc.toBSON());

        notifyToStartCloning(rawOpCtx, *recipient, doc);
        awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
        notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

        stateTransitionsGuard.wait(RecipientStateEnum::kStrictConsistency);
        stateTransitionsGuard.unset(RecipientStateEnum::kStrictConsistency);

        awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
        notifyReshardingCommitting(opCtx.get(), *recipient, doc);

        stateTransitionsGuard.wait(RecipientStateEnum::kDone);

        stepDown();
        stateTransitionsGuard.unset(RecipientStateEnum::kDone);
        ASSERT_EQ(recipient->getCompletionFuture().getNoThrow(),
                  ErrorCodes::InterruptedDueToReplStateChange);

        DBDirectClient client(opCtx.get());
        NamespaceString sourceNss =
            resharding::constructTemporaryReshardingNss(doc.getSourceNss(), doc.getSourceUUID());

        FindCommandRequest findRequest{NamespaceString::kRsOplogNamespace};
        findRequest.setFilter(BSON("ns" << sourceNss.toString_forTest() << "o2.shardCollection"
                                        << BSON("$exists" << true)));
        auto cursor = client.find(std::move(findRequest));

        ASSERT_TRUE(cursor->more()) << "Found no oplog entries for source collection";
        repl::OplogEntry shardCollectionOp(cursor->next());

        ASSERT_EQ(idl::serialize(shardCollectionOp.getOpType()),
                  idl::serialize(repl::OpTypeEnum::kNoop))
            << shardCollectionOp.getEntry();
        ASSERT_EQ(*shardCollectionOp.getUuid(), doc.getReshardingUUID())
            << shardCollectionOp.getEntry();
        ASSERT_EQ(shardCollectionOp.getObject()["msg"].type(), BSONType::object)
            << shardCollectionOp.getEntry();
        ASSERT_FALSE(shardCollectionOp.getFromMigrate());

        auto shardCollEventExpected = BSON("shardCollection" << sourceNss.toString_forTest()
                                                             << "shardKey" << newShardKeyPattern());
        ASSERT_BSONOBJ_EQ(*shardCollectionOp.getObject2(), shardCollEventExpected);

        stepUp(opCtx.get());
    }
}

TEST_F(ReshardingRecipientServiceTest, TruncatesXLErrorOnRecipientDocument) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(5568600,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        std::string xlErrMsg(6000, 'x');
        FailPointEnableBlock failpoint("reshardingRecipientFailsAfterTransitionToCloning",
                                       BSON("errmsg" << xlErrMsg));

        auto doc = makeRecipientDocument(testOptions);
        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartCloning(opCtx.get(), *recipient, doc);

        auto localTransitionToErrorFuture = recipient->awaitInStrictConsistencyOrError();
        ASSERT_OK(localTransitionToErrorFuture.getNoThrow());

        // The recipient still waits for the abort decision from the coordinator despite it
        // having errored locally. It is therefore safe to check its local state document until
        // RecipientStateMachine::abort() is called.
        {
            auto persistedDoc = getPersistedRecipientDocument(opCtx.get(), doc.getReshardingUUID());
            auto abortReason = persistedDoc.getMutableState().getAbortReason();
            ASSERT(abortReason);
            // The actual abortReason will be slightly larger than kReshardErrorMaxBytes bytes
            // due to the primitive truncation algorithm - Check that the total size is less
            // than kReshardErrorMaxBytes + a couple additional bytes to provide a buffer for
            // the field name sizes.
            int maxReshardErrorBytesCeiling = resharding::kReshardErrorMaxBytes + 200;
            ASSERT_LT(abortReason->objsize(), maxReshardErrorBytesCeiling);
            ASSERT_EQ(abortReason->getIntField("code"),
                      ErrorCodes::ReshardCollectionTruncatedError);
        }

        recipient->abort(false);
        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    }
}

TEST_F(ReshardingRecipientServiceTest, SkipCloningAndApplying) {
    // Set the failpoint to force the cloners and fetchers to fail to initialize so that the
    // recipient would fail if it does not skip cloning and applying.
    FailPointEnableBlock fp("failToCreateReshardingDataReplicationForTest");

    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(9110903,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        auto doc = makeRecipientDocument(testOptions);
        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartCloning(opCtx.get(), *recipient, doc);
        if (!testOptions.skipCloningAndApplying) {
            ASSERT_OK(recipient->awaitInStrictConsistencyOrError().getNoThrow());

            auto persistedDoc = getPersistedRecipientDocument(opCtx.get(), doc.getReshardingUUID());
            auto abortReason = persistedDoc.getMutableState().getAbortReason();
            ASSERT(abortReason);
            ASSERT_EQ(abortReason->getIntField("code"), ErrorCodes::InternalError);
            continue;
        }

        notifyReshardingCommitting(opCtx.get(), *recipient, doc);
        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    }
}

TEST_F(ReshardingRecipientServiceTest, skipCloning) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        externalState()->setShouldSkipCloning(testOptions.skipCloning);
        LOGV2(11192901,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        auto doc = makeRecipientDocument(testOptions);
        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartCloning(opCtx.get(), *recipient, doc);
        notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);
        ASSERT_OK(recipient->awaitInStrictConsistencyOrError().getNoThrow());

        notifyReshardingCommitting(opCtx.get(), *recipient, doc);
        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    }
}

TEST_F(ReshardingRecipientServiceTest, SkipBuildingIndexesPhase) {
    TestOptions testOptions{
        .isAlsoDonor = false,
        .skipCloningAndApplying = false,
        .skipCloning = false,
        .skipBuildingIndexes = true,
        .noChunksToCopy = false,
    };

    // Prevent the recipient from transitioning into the "strict-consistency" state since the mock
    // writes to the temporary resharding collection in one of steps below must be performed while
    // the recipient is in the "cloning" or "applying" state.
    PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                      RecipientStateEnum::kStrictConsistency};

    auto doc = makeRecipientDocument(testOptions);
    auto opCtx = makeOperationContext();
    RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
    auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    notifyToStartCloning(opCtx.get(), *recipient, doc);
    awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
    notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

    stateTransitionsGuard.unset(RecipientStateEnum::kStrictConsistency);
    ASSERT_OK(recipient->awaitInStrictConsistencyOrError().getNoThrow());

    // Verify the operation completed successfully - the metrics will be set, but the actual
    // index building work was skipped. Similar to skipCloning tests, we just verify functional
    // correctness rather than checking specific metric values.
    awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
    notifyReshardingCommitting(opCtx.get(), *recipient, doc);
    ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
}

TEST_F(ReshardingRecipientServiceTest, MetricsSuccessfullyShutDownOnUserCancelation) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(9297806,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        auto doc = makeRecipientDocument(testOptions);
        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartCloning(opCtx.get(), *recipient, doc);
        notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

        auto localTransitionToErrorFuture = recipient->awaitInStrictConsistencyOrError();
        ASSERT_OK(localTransitionToErrorFuture.getNoThrow());

        recipient->abort(true);
        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    }
}

TEST_F(ReshardingRecipientServiceTest, ReshardingMetricsBasic) {
    const std::vector<RecipientStateEnum> recipientStates{RecipientStateEnum::kCreatingCollection,
                                                          RecipientStateEnum::kCloning,
                                                          RecipientStateEnum::kBuildingIndex,
                                                          RecipientStateEnum::kApplying,
                                                          RecipientStateEnum::kStrictConsistency,
                                                          RecipientStateEnum::kDone};

    for (auto& testOptions : makeAllTestOptions()) {
        LOGV2(9297807,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        setNoChunksToCopy(testOptions);

        PauseDuringStateTransitions stateTransitionsGuard{controller(), recipientStates};
        auto opCtx = makeOperationContext();

        auto recipientDoc = makeRecipientDocument(testOptions);
        auto instanceId = BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName
                               << recipientDoc.getReshardingUUID());
        auto prevState = RecipientStateEnum::kUnused;

        auto coordinatorDoc = makeCoordinatorDocument(recipientDoc);
        insertDocuments(opCtx.get(),
                        NamespaceString::kConfigReshardingOperationsNamespace,
                        {coordinatorDoc.toBSON()});

        auto testRecipientMetrics =
            makeTestRecipientMetrics(testOptions, recipientDoc.getDonorShards());

        auto checkPersistedState = [&](RecipientStateMachine& recipient) {
            auto persistedRecipientDoc =
                getPersistedRecipientDocument(opCtx.get(), recipientDoc.getReshardingUUID());
            auto persistedCoordinatorDoc =
                getPersistedCoordinatorDocument(opCtx.get(), recipientDoc.getReshardingUUID());
            auto persistedRecipientState = persistedRecipientDoc.getMutableState().getState();

            checkRecipientMetrics(
                testOptions, testRecipientMetrics, persistedRecipientDoc, /*currOp=*/boost::none);
            checkCoordinatorMetrics(testOptions,
                                    testRecipientMetrics,
                                    persistedCoordinatorDoc,
                                    persistedRecipientState);

            if (persistedRecipientState >= RecipientStateEnum::kCloning) {
                ASSERT(persistedRecipientDoc.getCloneTimestamp());
            }
        };

        auto removeRecipientDocFailpoint =
            globalFailPointRegistry().find("removeRecipientDocFailpoint");
        auto timesEnteredFailPoint = removeRecipientDocFailpoint->setMode(FailPoint::alwaysOn);

        for (const auto state : recipientStates) {
            auto recipient = [&] {
                if (prevState == RecipientStateEnum::kUnused) {
                    RecipientStateMachine::insertStateDocument(opCtx.get(), recipientDoc);
                    return RecipientStateMachine::getOrCreate(
                        opCtx.get(), _service, recipientDoc.toBSON());
                } else {
                    auto [maybeRecipient, isPausedOrShutdown] =
                        RecipientStateMachine::lookup(opCtx.get(), _service, instanceId);
                    ASSERT_TRUE(maybeRecipient);
                    ASSERT_FALSE(isPausedOrShutdown);

                    // Allow the transition to prevState to succeed on this primary-only service
                    // instance.
                    stateTransitionsGuard.unset(prevState);
                    return *maybeRecipient;
                }
            }();

            mockDataReplicationStateIfNeeded(opCtx.get(),
                                             testOptions,
                                             testRecipientMetrics,
                                             recipientDoc.getCommonReshardingMetadata(),
                                             prevState,
                                             recipient->getMetricsForTest());

            if (prevState != RecipientStateEnum::kUnused) {
                // Allow the transition to prevState to succeed on this primary-only service
                // instance.
                stateTransitionsGuard.unset(prevState);
            }

            // Signal the coordinator's earliest state that allows the recipient's transition into
            // 'state' to be valid.
            switch (state) {
                case RecipientStateEnum::kCreatingCollection:
                case RecipientStateEnum::kCloning: {
                    notifyToStartCloning(opCtx.get(), *recipient, recipientDoc);
                    break;
                }
                case RecipientStateEnum::kStrictConsistency: {
                    awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, recipientDoc);
                    notifyCriticalSectionStarted(opCtx.get(), *recipient, recipientDoc);
                    break;
                }
                case RecipientStateEnum::kDone: {
                    awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, recipientDoc);
                    notifyReshardingCommitting(opCtx.get(), *recipient, recipientDoc);
                    break;
                }
                default:
                    break;
            }

            stateTransitionsGuard.wait(state);
            checkPersistedState(*recipient);

            prevState = state;
        }

        auto [maybeRecipient, isPausedOrShutdown] =
            RecipientStateMachine::lookup(opCtx.get(), _service, instanceId);
        ASSERT_TRUE(maybeRecipient);
        ASSERT_FALSE(isPausedOrShutdown);
        auto recipient = *maybeRecipient;

        stateTransitionsGuard.unset(RecipientStateEnum::kDone);
        awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, recipientDoc);
        notifyReshardingCommitting(opCtx.get(), *recipient, recipientDoc);

        removeRecipientDocFailpoint->waitForTimesEntered(timesEnteredFailPoint + 1);
        checkPersistedState(*recipient);

        removeRecipientDocFailpoint->setMode(FailPoint::off);
        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
        checkRecipientDocumentRemoved(opCtx.get());
    }
}

TEST_F(ReshardingRecipientServiceTest, RestoreMetricsAfterStepUp) {
    const std::vector<RecipientStateEnum> recipientStates{RecipientStateEnum::kCreatingCollection,
                                                          RecipientStateEnum::kCloning,
                                                          RecipientStateEnum::kBuildingIndex,
                                                          RecipientStateEnum::kApplying,
                                                          RecipientStateEnum::kStrictConsistency,
                                                          RecipientStateEnum::kDone};

    for (const auto& testOptions : makeAllTestOptions()) {
        LOGV2(9297808,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        setNoChunksToCopy(testOptions);

        PauseDuringStateTransitions stateTransitionsGuard{controller(), recipientStates};
        auto opCtx = makeOperationContext();

        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());
        auto prevState = RecipientStateEnum::kUnused;

        auto testRecipientMetrics = makeTestRecipientMetrics(testOptions, doc.getDonorShards());

        for (const auto state : recipientStates) {
            auto recipient = [&] {
                if (prevState == RecipientStateEnum::kUnused) {
                    RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
                    return RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());
                } else {
                    auto [maybeRecipient, isPausedOrShutdown] =
                        RecipientStateMachine::lookup(opCtx.get(), _service, instanceId);
                    ASSERT_TRUE(maybeRecipient);
                    ASSERT_FALSE(isPausedOrShutdown);

                    // Allow the transition to prevState to succeed on this primary-only service
                    // instance.
                    stateTransitionsGuard.unset(prevState);
                    return *maybeRecipient;
                }
            }();

            mockDataReplicationStateIfNeeded(opCtx.get(),
                                             testOptions,
                                             testRecipientMetrics,
                                             doc.getCommonReshardingMetadata(),
                                             prevState,
                                             recipient->getMetricsForTest());

            if (prevState != RecipientStateEnum::kUnused) {
                // Allow the transition to prevState to succeed on this primary-only
                // service instance.
                stateTransitionsGuard.unset(prevState);
            }

            // Signal the coordinator's earliest state that allows the recipient's transition into
            // 'state' to be valid. This mimics the real system where, upon step up, the new
            // RecipientStateMachine instance gets refreshed with the coordinator's most recent
            // state.
            switch (state) {
                case RecipientStateEnum::kCreatingCollection:
                case RecipientStateEnum::kCloning: {
                    notifyToStartCloning(opCtx.get(), *recipient, doc);
                    break;
                }
                case RecipientStateEnum::kStrictConsistency: {
                    awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
                    notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);
                    break;
                }
                case RecipientStateEnum::kDone: {
                    awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
                    notifyReshardingCommitting(opCtx.get(), *recipient, doc);
                    break;
                }
                default:
                    break;
            }
            // Step down before the transition to state can complete.
            stateTransitionsGuard.wait(state);

            auto persistedDoc = getPersistedRecipientDocument(opCtx.get(), doc.getReshardingUUID());
            auto currOp = recipient
                              ->reportForCurrentOp(
                                  MongoProcessInterface::CurrentOpConnectionsMode::kExcludeIdle,
                                  MongoProcessInterface::CurrentOpSessionsMode::kExcludeIdle)
                              .value();

            ASSERT_EQ(currOp.getStringField("recipientState"),
                      idl::serialize(persistedDoc.getMutableState().getState()));
            checkRecipientMetrics(testOptions, testRecipientMetrics, persistedDoc, currOp);

            stepDown();

            ASSERT_EQ(recipient->getCompletionFuture().getNoThrow(),
                      ErrorCodes::InterruptedDueToReplStateChange);

            prevState = state;
            if (state == RecipientStateEnum::kApplying ||
                state == RecipientStateEnum::kStrictConsistency) {
                // If metrics are being verified in the next pass, ensure a retry does not alter
                // values.
                auto fp =
                    globalFailPointRegistry().find("reshardingOpCtxKilledWhileRestoringMetrics");
                fp->setMode(FailPoint::nTimes, 1);
            }

            recipient.reset();
            if (state != RecipientStateEnum::kDone) {
                stepUp(opCtx.get());
            }
        }

        stepUp(opCtx.get());
    }
}

TEST_F(ReshardingRecipientServiceTest, RestoreMetricsAfterStepUpWithMissingProgressDoc) {
    for (const auto& testOptions : makeAllTestOptions()) {
        LOGV2(9297809,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());
        auto opCtx = makeOperationContext();

        auto donorShards = doc.getDonorShards();
        for (unsigned i = 0; i < donorShards.size(); i++) {
            if (i == 0) {
                continue;
            }

            RecipientMetricsForDonor metricsForDonor;
            metricsForDonor.shardId = donorShards[i].getShardId();
            metricsForDonor.metrics.oplogFetched = i;
            metricsForDonor.metrics.oplogApplied = metricsForDonor.metrics.oplogFetched;

            mockOplogFetcherAndApplierStateForDonor(opCtx.get(),
                                                    testOptions,
                                                    std::move(metricsForDonor),
                                                    doc.getCommonReshardingMetadata());
        }

        for (unsigned i = 0; i < donorShards.size(); i++) {
            donorShards[i].setMinFetchTimestamp(Timestamp{10 + i, i});
        }
        doc.setDonorShards(donorShards);
        ReshardingRecipientMetrics metrics;
        metrics.setApproxDocumentsToCopy(approxDocumentsToCopy);
        metrics.setApproxBytesToCopy(approxBytesToCopy);
        doc.setMetrics(std::move(metrics));

        auto mutableState = doc.getMutableState();
        mutableState.setState(RecipientStateEnum::kApplying);
        mutableState.setNumDocumentsCloned(0);  // Needed for performVerification.
        mutableState.setTotalDocumentSize(0);
        doc.setMutableState(mutableState);
        doc.setCloneTimestamp(*donorShards.back().getMinFetchTimestamp());
        doc.setStartConfigTxnCloneTime(Date_t::now());

        auto metadata = doc.getCommonReshardingMetadata();
        metadata.setStartTime(Date_t::now());
        metadata.setPerformVerification(testOptions.performVerification);
        doc.setCommonReshardingMetadata(metadata);

        if (testOptions.performVerification && !testOptions.skipCloningAndApplying) {
            doc.setChangeStreamsMonitor(createChangeStreamsMonitorContext(opCtx.get()));
        }

        createTempReshardingCollection(opCtx.get(), doc);

        PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                          RecipientStateEnum::kStrictConsistency};
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
        notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

        stateTransitionsGuard.wait(RecipientStateEnum::kStrictConsistency);
        stateTransitionsGuard.unset(RecipientStateEnum::kStrictConsistency);

        awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
        notifyReshardingCommitting(opCtx.get(), *recipient, doc);
        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    }
}

TEST_F(ReshardingRecipientServiceTest, AbortWhileChangeStreamsMonitorInProgress) {
    TestOptions testOptions{.isAlsoDonor = false, .performVerification = true};

    // Skip the oplog write so the CSM is genuinely waiting for the finalEvent that
    // will never arrive — this is the window where abort should interrupt it.
    auto skipOplogWriteFp =
        globalFailPointRegistry().find("reshardingSkipWriteStrictConsistencyOplog");
    auto timesEnteredFp = skipOplogWriteFp->setMode(FailPoint::alwaysOn);

    auto doc = makeRecipientDocument(testOptions);
    auto opCtx = makeOperationContext();
    auto rawOpCtx = opCtx.get();

    RecipientStateMachine::insertStateDocument(rawOpCtx, doc);
    auto recipient = RecipientStateMachine::getOrCreate(rawOpCtx, _service, doc.toBSON());

    notifyToStartCloning(rawOpCtx, *recipient, doc);
    awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
    notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

    // Wait for the failpoint — kStrictConsistency is persisted and the oplog write was
    // skipped. The state machine is about to enter _awaitChangeStreamsMonitorCompleted.
    skipOplogWriteFp->waitForTimesEntered(timesEnteredFp + 1);
    skipOplogWriteFp->setMode(FailPoint::off);

    recipient->abort(false);

    auto status = recipient->awaitChangeStreamsMonitorCompleted().getNoThrow();
    ASSERT((status == ErrorCodes::CallbackCanceled) || (status == ErrorCodes::Interrupted))
        << "Expected CSM to be interrupted by abort, got: " << status;
    ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
}

TEST_F(ReshardingRecipientServiceTest, RetryableErrorDuringChangeStreamsMonitorTriggersRecreation) {
    TestOptions testOptions{.isAlsoDonor = false, .performVerification = true};
    LOGV2(10903207,
          "Running case",
          "test"_attr = unittest::getTestName(),
          "testOptions"_attr = testOptions);

    // Guard on kStrictConsistency transition so that reshardDoneCatchUp oplog does not race with
    // writeToCollection, which can cause the recreated monitor to report the wrong delta.
    PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                      RecipientStateEnum::kStrictConsistency};

    // Fire the failpoint once with a retryable error. The monitor should clean up, recreate
    // itself from the last persisted resume token, and complete normally.
    auto fp = globalFailPointRegistry().find(
        "reshardingRecipientFailsUpdatingChangeStreamsMonitorProgress");
    fp->setMode(FailPoint::nTimes, 1, BSON("errorCode" << ErrorCodes::HostUnreachable));

    auto doc = makeRecipientDocument(testOptions);
    auto opCtx = makeOperationContext();
    RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
    auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    notifyToStartCloning(opCtx.get(), *recipient, doc);
    awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
    notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

    stateTransitionsGuard.wait(RecipientStateEnum::kStrictConsistency);
    stateTransitionsGuard.unset(RecipientStateEnum::kStrictConsistency);

    awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
    notifyReshardingCommitting(opCtx.get(), *recipient, doc);

    ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    checkRecipientDocumentRemoved(opCtx.get());
}

TEST_F(ReshardingRecipientServiceTest,
       AwaitChangeStreamsMonitorCompletedReturnsZeroWhenSkipCloningAndApplying) {
    // A recipient that won't own any chunks skips cloning and applying, and intentionally does
    // not start its change streams monitor. The coordinator's recipient fetch command still
    // queries every recipient via awaitChangeStreamsMonitorCompleted(); for skip-cloning
    // recipients it must return a delta of 0 so verification can complete (rather than blocking
    // forever on a promise that will never be fulfilled).
    TestOptions testOptions{.isAlsoDonor = false,
                            .skipCloningAndApplying = true,
                            .noChunksToCopy = true,
                            .performVerification = true};

    auto doc = makeRecipientDocument(testOptions);
    auto opCtx = makeOperationContext();
    RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
    auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    auto swDocumentsDelta = recipient->awaitChangeStreamsMonitorCompleted().getNoThrow(opCtx.get());
    ASSERT_OK(swDocumentsDelta.getStatus());
    ASSERT_EQ(swDocumentsDelta.getValue(), 0);

    recipient->abort(/*isUserCancelled=*/false);
    ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
}

TEST_F(ReshardingRecipientServiceTest,
       AwaitChangeStreamsMonitorCompletedReturnsIllegalOperationWhenVerificationDisabled) {
    TestOptions testOptions{.isAlsoDonor = false, .performVerification = false};

    auto doc = makeRecipientDocument(testOptions);
    auto opCtx = makeOperationContext();
    RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
    auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    auto swDocumentsDelta = recipient->awaitChangeStreamsMonitorCompleted().getNoThrow(opCtx.get());
    ASSERT_EQ(swDocumentsDelta.getStatus(), ErrorCodes::IllegalOperation);

    recipient->abort(/*isUserCancelled=*/false);
    ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
}

TEST_F(ReshardingRecipientServiceTest, AbortWhileWaitingForCriticalSectionStarted) {
    for (auto& testOptions : makeBasicTestOptions()) {
        if (!testOptions.skipCloningAndApplying) {
            // A recipient only explicitly waits for the critical section to start before
            // transitioning to "strict-consistency" when it skips cloning and applying.
            continue;
        }

        for (bool isUserCancelled : {false, true}) {
            testOptions.abortOptions.emplace(isUserCancelled);

            LOGV2(11400403,
                  "Running case",
                  "test"_attr = unittest::getTestName(),
                  "testOptions"_attr = testOptions);
            auto waitForCriticalSectionFailPoint = globalFailPointRegistry().find(
                "reshardingPauseRecipientBeforeWaitingForCriticalSection");
            auto timesEnteredFailPoint =
                waitForCriticalSectionFailPoint->setMode(FailPoint::alwaysOn);

            auto doc = makeRecipientDocument(testOptions);
            auto instanceId = BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName
                                   << doc.getReshardingUUID());

            auto opCtx = makeOperationContext();
            RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
            auto recipient =
                RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

            notifyToStartCloning(opCtx.get(), *recipient, doc);
            auto changeStreamsMonitorStartedStatus =
                recipient->awaitChangeStreamsMonitorStartedForTest().getNoThrow();
            ASSERT_EQ(changeStreamsMonitorStartedStatus, ErrorCodes::IllegalOperation);

            waitForCriticalSectionFailPoint->waitForTimesEntered(timesEnteredFailPoint + 1);
            waitForCriticalSectionFailPoint->setMode(FailPoint::off);
            // Wait for the recipient to start waiting on the promise for critical section started.
            opCtx->sleepFor(Milliseconds(1));
            recipient->abort(testOptions.abortOptions->isUserCancelled);

            auto changeStreamsMonitorCompletedStatus =
                recipient->awaitChangeStreamsMonitorCompleted().getNoThrow();
            ASSERT_EQ(changeStreamsMonitorCompletedStatus, ErrorCodes::IllegalOperation);
            ASSERT_EQ(recipient->awaitInStrictConsistencyOrError().getNoThrow(),
                      ErrorCodes::ReshardCollectionAborted);
            ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
            checkRecipientDocumentRemoved(opCtx.get());
        }
    }
}

TEST_F(ReshardingRecipientServiceTest, AbortAfterStepUpWithAbortReasonFromCoordinator) {
    repl::primaryOnlyServiceTestStepUpWaitForRebuildComplete.setMode(FailPoint::alwaysOn);
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(8743301,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        auto removeRecipientDocFailpoint =
            globalFailPointRegistry().find("removeRecipientDocFailpoint");
        auto timesEnteredFailPoint = removeRecipientDocFailpoint->setMode(FailPoint::alwaysOn);

        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();
        if (testOptions.isAlsoDonor) {
            createSourceCollection(opCtx.get(), doc);
        }

        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());
        recipient->abort(false);
        removeRecipientDocFailpoint->waitForTimesEntered(timesEnteredFailPoint + 1);

        // Ensure the node is aborting with abortReason from coordinator.
        {
            auto persistedDoc = getPersistedRecipientDocument(opCtx.get(), doc.getReshardingUUID());
            auto state = persistedDoc.getMutableState().getState();
            ASSERT_EQ(state, RecipientStateEnum::kDone);

            auto abortReason = persistedDoc.getMutableState().getAbortReason();
            ASSERT(abortReason);
            ASSERT_EQ(abortReason->getIntField("code"),
                      resharding::kCoordinatorAbortedError.code());
            ASSERT_EQ(abortReason->getStringField("errmsg"),
                      resharding::kCoordinatorAbortedError.reason());
        }

        stepDown();
        ASSERT_EQ(recipient->getCompletionFuture().getNoThrow(),
                  ErrorCodes::InterruptedDueToReplStateChange);
        recipient.reset();

        stepUp(opCtx.get());
        removeRecipientDocFailpoint->waitForTimesEntered(timesEnteredFailPoint + 2);

        auto [maybeRecipient, isPausedOrShutdown] =
            RecipientStateMachine::lookup(opCtx.get(), _service, instanceId);
        ASSERT_TRUE(maybeRecipient);
        ASSERT_FALSE(isPausedOrShutdown);
        recipient = *maybeRecipient;

        removeRecipientDocFailpoint->setMode(FailPoint::off);
        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
        checkRecipientDocumentRemoved(opCtx.get());
    }
}

TEST_F(ReshardingRecipientServiceTest, FailoverDuringErrorState) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(8916100,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        std::string errMsg("Simulating an unrecoverable error for testing");
        FailPointEnableBlock failpoint("reshardingRecipientFailsAfterTransitionToCloning",
                                       BSON("errmsg" << errMsg));

        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartCloning(opCtx.get(), *recipient, doc);

        auto localTransitionToErrorFuture = recipient->awaitInStrictConsistencyOrError();
        ASSERT_OK(localTransitionToErrorFuture.getNoThrow());

        stepDown();
        ASSERT_EQ(recipient->getCompletionFuture().getNoThrow(),
                  ErrorCodes::InterruptedDueToReplStateChange);
        recipient.reset();

        stepUp(opCtx.get());

        auto [maybeRecipient, isPausedOrShutdown] =
            RecipientStateMachine::lookup(opCtx.get(), _service, instanceId);
        ASSERT_TRUE(maybeRecipient);
        ASSERT_FALSE(isPausedOrShutdown);
        recipient = *maybeRecipient;

        {
            auto persistedDoc = getPersistedRecipientDocument(opCtx.get(), doc.getReshardingUUID());
            auto state = persistedDoc.getMutableState().getState();
            ASSERT_EQ(state, RecipientStateEnum::kError);
            ASSERT(persistedDoc.getMutableState().getAbortReason());
        }

        recipient->abort(false);
        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    }
}

// The index specs for the source and temporary collections are both defaulted to empty vectors,
// so the verification will pass since both index specs are equal.
TEST_F(ReshardingRecipientServiceTest, TestVerifyIndexSpecsHappyPath) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(11863900,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                          RecipientStateEnum::kStrictConsistency};
        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartCloning(opCtx.get(), *recipient, doc);
        awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
        notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

        stateTransitionsGuard.wait(RecipientStateEnum::kStrictConsistency);
        stateTransitionsGuard.unset(RecipientStateEnum::kStrictConsistency);

        awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
        notifyReshardingCommitting(opCtx.get(), *recipient, doc);

        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    }
}

TEST_F(ReshardingRecipientServiceTest, TestVerifyIndexSpecsThrowsExceptionOnMismatchedIndexes) {
    // Set sourceCollectionIndexSpecs to create mismatched index specs.
    sourceCollectionIndexSpecs = {BSON("key" << BSON("a" << 1) << "name"
                                             << "a_1")};

    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(11863901,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);

        boost::optional<PauseDuringStateTransitions> stateTransitionsGuard;
        stateTransitionsGuard.emplace(controller(), RecipientStateEnum::kError);

        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartCloning(opCtx.get(), *recipient, doc);

        // Ensure we get to the errored state when we try to match index specs.
        // If we do not get to an errored state this test should hang here and time out.
        stateTransitionsGuard->wait(RecipientStateEnum::kError);
        stateTransitionsGuard->unset(RecipientStateEnum::kError);

        recipient->abort(false);

        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    }
}

TEST_F(ReshardingRecipientServiceTest,
       TestVerifyIndexSpecsDoesNotPerformVerificationIfFeatureFlagIsNotSet) {
    unittest::ServerParameterGuard indexVerificationServerParameter("reshardingIndexVerification",
                                                                    false);
    // Enable the resharding verification feature flag to verify that it does not override the index
    // validation parameter.
    unittest::ServerParameterGuard countVerificationFeatureFlag("featureFlagReshardingVerification",
                                                                true);

    // Set sourceCollectionIndexSpecs to create mismatched index specs.
    sourceCollectionIndexSpecs = {BSON("key" << BSON("a" << 1) << "name"
                                             << "a_1")};

    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(11863902,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                          RecipientStateEnum::kStrictConsistency};
        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartCloning(opCtx.get(), *recipient, doc);
        awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
        notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

        stateTransitionsGuard.wait(RecipientStateEnum::kStrictConsistency);
        stateTransitionsGuard.unset(RecipientStateEnum::kStrictConsistency);

        awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
        notifyReshardingCommitting(opCtx.get(), *recipient, doc);

        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    }
}

// The collection options for the source and temporary collections are both defaulted to BSONObj(),
// so this test will pass since both collection options are equal.
TEST_F(ReshardingRecipientServiceTest, TestVerifyCollectionOptionsHappyPath) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(9799201,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                          RecipientStateEnum::kStrictConsistency};
        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartCloning(opCtx.get(), *recipient, doc);
        awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
        notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

        stateTransitionsGuard.wait(RecipientStateEnum::kStrictConsistency);
        stateTransitionsGuard.unset(RecipientStateEnum::kStrictConsistency);

        awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
        notifyReshardingCommitting(opCtx.get(), *recipient, doc);

        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    }
}

TEST_F(ReshardingRecipientServiceTest,
       TestVerifyCollectionOptionsThrowsExceptionOnMismatchedOptions) {
    // Set tempReshardingCollectionOptions to create mismatched collection options.
    tempReshardingCollectionOptions = BSONObjBuilder().append("viewOn", "bar").obj();

    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(9799202,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);

        boost::optional<PauseDuringStateTransitions> stateTransitionsGuard;
        stateTransitionsGuard.emplace(controller(), RecipientStateEnum::kError);

        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartCloning(opCtx.get(), *recipient, doc);

        // Ensure we get to the errored state when we try to match options.
        // If we do not get to an errored state this test should hang here and time out.
        stateTransitionsGuard->wait(RecipientStateEnum::kError);
        stateTransitionsGuard->unset(RecipientStateEnum::kError);

        recipient->abort(false);

        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    }
}

// Creates mismatched collection options with the feature flag turned off.
// If the feature was turned on we would catch the mismatched options and throw an exception.
TEST_F(ReshardingRecipientServiceTest,
       TestVerifyCollectionOptionsDoesNotPerformVerificationIfFeatureFlagIsNotSet) {
    unittest::ServerParameterGuard collectionOptionsVerificationServerParameter(
        "reshardingCollectionOptionsVerification", false);

    // Set tempReshardingCollectionOptions to create mismatched collection options.
    tempReshardingCollectionOptions = BSONObjBuilder().append("viewOn", "bar").obj();

    // Enable the resharding verification feature flag to verify that it does not override the
    // collection options validation parameter.
    unittest::ServerParameterGuard countVerificationFeatureFlag("featureFlagReshardingVerification",
                                                                true);
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(9799203,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                          RecipientStateEnum::kStrictConsistency};
        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartCloning(opCtx.get(), *recipient, doc);
        awaitChangeStreamsMonitorStarted(opCtx.get(), *recipient, doc);
        notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);

        stateTransitionsGuard.wait(RecipientStateEnum::kStrictConsistency);
        stateTransitionsGuard.unset(RecipientStateEnum::kStrictConsistency);

        awaitChangeStreamsMonitorCompleted(opCtx.get(), *recipient, doc);
        notifyReshardingCommitting(opCtx.get(), *recipient, doc);

        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    }
}

TEST_F(ReshardingRecipientServiceTest, VerifyRecipientRetriesOnLockTimeoutError) {
    const std::vector<RecipientStateEnum> recipientPhases{RecipientStateEnum::kCreatingCollection,
                                                          RecipientStateEnum::kCloning,
                                                          RecipientStateEnum::kBuildingIndex,
                                                          RecipientStateEnum::kApplying,
                                                          RecipientStateEnum::kStrictConsistency};

    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(10568802,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        PauseDuringStateTransitions phaseTransitionsGuard{controller(), {recipientPhases}};
        auto doc = makeRecipientDocument(testOptions);
        auto instanceId =
            BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        // Start a thread to create randomized lock/unlock contention.
        const ResourceId resId(RESOURCE_COLLECTION, doc.getTempReshardingNss());
        Locker locker(opCtx->getServiceContext());
        Atomic<bool> keepRunning{true};
        stdx::thread lockThread(
            [&] { runRandomizedLocking(opCtx.get(), locker, resId, keepRunning); });

        notifyToStartCloning(opCtx.get(), *recipient, doc);
        for (const auto& phase : recipientPhases) {
            if (phase == RecipientStateEnum::kStrictConsistency) {
                notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);
            }
            phaseTransitionsGuard.wait(phase);
            sleepFor(Milliseconds(100));
            phaseTransitionsGuard.unset(phase);
        }

        // Signal the thread to stop and wait for its completion.
        keepRunning.store(false);
        lockThread.join();

        notifyCriticalSectionStarted(opCtx.get(), *recipient, doc);
        notifyReshardingCommitting(opCtx.get(), *recipient, doc);
        ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    }
}

TEST_F(ReshardingRecipientServiceTest, UnrecoverableErrorDuringCreatingCollection) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(10494600,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        runUnrecoverableErrorTest(
            testOptions, RecipientStateEnum::kCreatingCollection, kRefreshCatalogCache);
    }
}

TEST_F(ReshardingRecipientServiceTest, UnrecoverableErrorDuringCloning) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(10494601,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        runUnrecoverableErrorTest(testOptions, RecipientStateEnum::kCloning, kMakeDataReplication);
    }
}

TEST_F(ReshardingRecipientServiceTest, UnrecoverableErrorDuringBuildingIndex) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(10494602,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        runUnrecoverableErrorTest(
            testOptions, RecipientStateEnum::kBuildingIndex, kGetCollectionIndexes);
    }
}

TEST_F(ReshardingRecipientServiceTest, UnrecoverableErrorDuringApplying) {
    for (const auto& testOptions : makeBasicTestOptions()) {
        LOGV2(10494603,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        runUnrecoverableErrorTest(
            testOptions, RecipientStateEnum::kApplying, kEnsureReshardingStashCollectionsEmpty);
    }
}


TEST_F(ReshardingRecipientServiceTest, StepDownBeforeRunFulfillsCompletionPromise) {
    auto testOptions = makeBasicTestOptions().front();

    auto& fp = repl::PrimaryOnlyServiceHangBeforeRunningInstance;
    auto timesEntered = fp.setMode(FailPoint::alwaysOn);

    auto doc = makeRecipientDocument(testOptions);
    auto opCtx = makeOperationContext();
    RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
    auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    fp.waitForTimesEntered(timesEntered + 1);
    stepDown();

    ASSERT_EQ(recipient->getCompletionFuture().getNoThrow(),
              ErrorCodes::InterruptedDueToReplStateChange);

    fp.setMode(FailPoint::off);
}

// Compares every field of two snapshots.
void assertSnapshotsEqual(const RecipientTransitionSnapshot& a,
                          const RecipientTransitionSnapshot& b) {
    ASSERT_BSONOBJ_EQ(a.ctx.toBSON(), b.ctx.toBSON());
    ASSERT_EQ(a.cloneTimestamp, b.cloneTimestamp);
    ASSERT_EQ(a.approxDocumentsToCopy, b.approxDocumentsToCopy);
    ASSERT_EQ(a.approxBytesToCopy, b.approxBytesToCopy);
    ASSERT_EQ(a.startConfigTxnCloneTime, b.startConfigTxnCloneTime);
    ASSERT_EQ(a.changeStreamsMonitor.has_value(), b.changeStreamsMonitor.has_value());
    if (a.changeStreamsMonitor) {
        ASSERT_BSONOBJ_EQ(a.changeStreamsMonitor->toBSON(), b.changeStreamsMonitor->toBSON());
    }
    ASSERT_BSONOBJ_EQ(a.options.toBSON(), b.options.toBSON());
    ASSERT_EQ(a.performVerification, b.performVerification);
}

DonorShardFetchTimestamp makeDonorWithMinFetch(std::string_view shard,
                                               boost::optional<Timestamp> ts) {
    DonorShardFetchTimestamp donor{ShardId{std::string{shard}}};
    donor.setMinFetchTimestamp(ts);
    return donor;
}

// A snapshot of a recipient that has not received its clone details yet.
RecipientTransitionSnapshot makeSnapshotBeforeCloneDetails() {
    RecipientTransitionSnapshot s{
        .options = ReshardingRecipientOptions{{}, /*minimumOperationDurationMillis=*/5}};
    s.ctx.setState(RecipientStateEnum::kAwaitingFetchTimestamp);
    s.options.setDonorShards({makeDonorWithMinFetch("donor1", boost::none),
                              makeDonorWithMinFetch("donor2", boost::none)});
    s.options.setSkipCloning(true);
    s.performVerification = true;
    return s;
}

// A snapshot that holds clone details and a config start time.
RecipientTransitionSnapshot makeClonedSnapshot() {
    auto s = makeSnapshotBeforeCloneDetails();
    s.cloneTimestamp = Timestamp(3, 1);
    s.approxDocumentsToCopy = 10;
    s.approxBytesToCopy = 20;
    s.startConfigTxnCloneTime = Date_t::fromMillisSinceEpoch(5);
    return s;
}

RecipientShardContext makeCtxInState(RecipientStateEnum state) {
    RecipientShardContext ctx;
    ctx.setState(state);
    return ctx;
}

TEST(ReshardingRecipientProposedSnapshotTest, ContextOnlyChangeKeepsEverythingElse) {
    auto before = makeClonedSnapshot();
    before.ctx.setState(RecipientStateEnum::kApplying);
    before.ctx.setNumDocumentsCloned(7);
    // Absent from the new context, so a merge of the contexts would keep it.
    before.ctx.setTotalDocumentSize(500);
    before.changeStreamsMonitor = ChangeStreamsMonitorContext{Timestamp(4, 1), 2};

    auto newCtx = makeCtxInState(RecipientStateEnum::kStrictConsistency);
    newCtx.setNumDocumentsCloned(99);
    auto proposed =
        resharding::makeProposedSnapshot(before, resharding::RecipientProposedChanges{newCtx});

    // The context is replaced as a whole, not merged.
    auto expected = before;
    expected.ctx = newCtx;
    assertSnapshotsEqual(proposed, expected);
}

TEST(ReshardingRecipientProposedSnapshotTest, CloneDetailsOverlayOptionsAndMetrics) {
    const auto before = makeSnapshotBeforeCloneDetails();

    ReshardingRecipientPromises::CloneDetails details{
        Timestamp(12, 1),
        /*approxDocumentsToCopy=*/100,
        /*approxBytesToCopy=*/1000,
        {makeDonorWithMinFetch("donor1", Timestamp(10, 1)),
         makeDonorWithMinFetch("donor2", Timestamp(12, 1))}};
    auto proposed = resharding::makeProposedSnapshot(
        before,
        resharding::RecipientProposedChanges{
            makeCtxInState(RecipientStateEnum::kCreatingCollection), details});

    auto expected = before;
    expected.ctx = makeCtxInState(RecipientStateEnum::kCreatingCollection);
    expected.cloneTimestamp = Timestamp(12, 1);
    expected.approxDocumentsToCopy = 100;
    expected.approxBytesToCopy = 1000;
    expected.options.setDonorShards({makeDonorWithMinFetch("donor1", Timestamp(10, 1)),
                                     makeDonorWithMinFetch("donor2", Timestamp(12, 1))});
    assertSnapshotsEqual(proposed, expected);
}

TEST(ReshardingRecipientProposedSnapshotTest, ConfigStartTimeOverlaysOnlyThatField) {
    const auto before = makeClonedSnapshot();

    resharding::RecipientProposedChanges changes{makeCtxInState(RecipientStateEnum::kCloning)};
    changes.configStartTime = Date_t::fromMillisSinceEpoch(77);
    auto proposed = resharding::makeProposedSnapshot(before, std::move(changes));

    auto expected = before;
    expected.ctx = makeCtxInState(RecipientStateEnum::kCloning);
    expected.startConfigTxnCloneTime = Date_t::fromMillisSinceEpoch(77);
    assertSnapshotsEqual(proposed, expected);
}

TEST(ReshardingRecipientProposedSnapshotTest, ChangeStreamsMonitorOverlaysOnlyThatField) {
    const auto before = makeClonedSnapshot();

    resharding::RecipientProposedChanges changes{makeCtxInState(RecipientStateEnum::kApplying)};
    changes.changeStreamsMonitor = ChangeStreamsMonitorContext{Timestamp(13, 1), 0};
    auto proposed = resharding::makeProposedSnapshot(before, std::move(changes));

    auto expected = before;
    expected.ctx = makeCtxInState(RecipientStateEnum::kApplying);
    expected.changeStreamsMonitor = ChangeStreamsMonitorContext{Timestamp(13, 1), 0};
    assertSnapshotsEqual(proposed, expected);
}

TEST(ReshardingRecipientProposedSnapshotTest, AllChangesTogether) {
    const auto before = makeSnapshotBeforeCloneDetails();

    resharding::RecipientProposedChanges changes{
        makeCtxInState(RecipientStateEnum::kCreatingCollection)};
    changes.cloneDetails = ReshardingRecipientPromises::CloneDetails{
        Timestamp(12, 1), 100, 1000, {makeDonorWithMinFetch("donor1", Timestamp(10, 1))}};
    changes.configStartTime = Date_t::fromMillisSinceEpoch(77);
    changes.changeStreamsMonitor = ChangeStreamsMonitorContext{Timestamp(13, 1), 0};
    auto proposed = resharding::makeProposedSnapshot(before, std::move(changes));

    ASSERT_EQ(proposed.ctx.getState(), RecipientStateEnum::kCreatingCollection);
    ASSERT_EQ(proposed.cloneTimestamp, Timestamp(12, 1));
    ASSERT_EQ(proposed.approxDocumentsToCopy, int64_t{100});
    ASSERT_EQ(proposed.approxBytesToCopy, int64_t{1000});
    ASSERT_EQ(proposed.options.getDonorShards().size(), 1U);
    ASSERT_EQ(proposed.startConfigTxnCloneTime, Date_t::fromMillisSinceEpoch(77));
    ASSERT(proposed.changeStreamsMonitor);
    ASSERT_EQ(proposed.changeStreamsMonitor->getStartAtOperationTime(), Timestamp(13, 1));
    ASSERT_TRUE(proposed.performVerification);
}

TEST_F(ReshardingRecipientServiceTest, ReadDurableSnapshotReadsThePersistedFields) {
    auto testOptions = makeBasicTestOptions().front();
    testOptions.performVerification = true;
    testOptions.skipCloning = true;

    auto doc = makeRecipientDocument(testOptions);
    doc.setCloneTimestamp(Timestamp(12, 1));
    doc.setStartConfigTxnCloneTime(Date_t::fromMillisSinceEpoch(77));
    doc.setChangeStreamsMonitor(ChangeStreamsMonitorContext{Timestamp(13, 1), 4});
    ReshardingRecipientMetrics metrics;
    metrics.setApproxDocumentsToCopy(100);
    metrics.setApproxBytesToCopy(1000);
    doc.setMetrics(std::move(metrics));
    auto donors = doc.getDonorShards();
    donors[0].setMinFetchTimestamp(Timestamp(10, 1));
    doc.setDonorShards(std::move(donors));
    auto ctx = doc.getMutableState();
    ctx.setNumDocumentsCloned(55);
    doc.setMutableState(std::move(ctx));

    auto opCtx = makeOperationContext();
    RecipientStateMachine::insertStateDocument(opCtx.get(), doc);

    RecipientStateMachine recipient{checked_cast<ReshardingRecipientService*>(_service),
                                    doc,
                                    std::make_unique<ExternalStateForTest>(),
                                    getServiceContext()};

    auto snapshot = recipient.readDurableSnapshotForTest(opCtx.get());
    ASSERT(snapshot);
    ASSERT_EQ(snapshot->ctx.getState(), _initialRecipientState);
    ASSERT_EQ(snapshot->ctx.getNumDocumentsCloned(), int64_t{55});
    ASSERT_EQ(snapshot->cloneTimestamp, Timestamp(12, 1));
    ASSERT_EQ(snapshot->approxDocumentsToCopy, int64_t{100});
    ASSERT_EQ(snapshot->approxBytesToCopy, int64_t{1000});
    ASSERT_EQ(snapshot->startConfigTxnCloneTime, Date_t::fromMillisSinceEpoch(77));
    ASSERT(snapshot->changeStreamsMonitor);
    ASSERT_EQ(snapshot->changeStreamsMonitor->getStartAtOperationTime(), Timestamp(13, 1));
    ASSERT_EQ(snapshot->changeStreamsMonitor->getDocumentsDelta(), 4);
    ASSERT_EQ(snapshot->options.getDonorShards().size(), 3U);
    ASSERT_EQ(snapshot->options.getDonorShards()[0].getMinFetchTimestamp(), Timestamp(10, 1));
    ASSERT_EQ(snapshot->options.getMinimumOperationDurationMillis(), 5);
    ASSERT_TRUE(snapshot->options.getSkipCloning());
    ASSERT_TRUE(snapshot->performVerification);
}

TEST_F(ReshardingRecipientServiceTest, ReadDurableSnapshotOfFreshDocumentHasNoCloneDetails) {
    auto testOptions = makeBasicTestOptions().front();
    auto doc = makeRecipientDocument(testOptions);
    auto opCtx = makeOperationContext();
    RecipientStateMachine::insertStateDocument(opCtx.get(), doc);

    RecipientStateMachine recipient{checked_cast<ReshardingRecipientService*>(_service),
                                    doc,
                                    std::make_unique<ExternalStateForTest>(),
                                    getServiceContext()};

    auto snapshot = recipient.readDurableSnapshotForTest(opCtx.get());
    ASSERT(snapshot);
    ASSERT_FALSE(snapshot->cloneTimestamp);
    ASSERT_FALSE(snapshot->approxDocumentsToCopy);
    ASSERT_FALSE(snapshot->approxBytesToCopy);
    ASSERT_FALSE(snapshot->startConfigTxnCloneTime);
    ASSERT_FALSE(snapshot->changeStreamsMonitor);
}

TEST_F(ReshardingRecipientServiceTest, ReadDurableSnapshotIgnoresOtherOperationsDocuments) {
    auto testOptions = makeBasicTestOptions().front();
    auto doc = makeRecipientDocument(testOptions);
    auto opCtx = makeOperationContext();

    // Inserted first, so an unfiltered read would return it.
    auto other = makeRecipientDocument(testOptions);
    other.setCloneTimestamp(Timestamp(12, 1));
    RecipientStateMachine::insertStateDocument(opCtx.get(), other);
    RecipientStateMachine::insertStateDocument(opCtx.get(), doc);

    RecipientStateMachine recipient{checked_cast<ReshardingRecipientService*>(_service),
                                    doc,
                                    std::make_unique<ExternalStateForTest>(),
                                    getServiceContext()};

    auto snapshot = recipient.readDurableSnapshotForTest(opCtx.get());
    ASSERT(snapshot);
    ASSERT_FALSE(snapshot->cloneTimestamp);
}

TEST_F(ReshardingRecipientServiceTest, ReadDurableSnapshotReturnsNoneWhenDocumentIsMissing) {
    auto testOptions = makeBasicTestOptions().front();
    auto doc = makeRecipientDocument(testOptions);
    // The document is never inserted.
    RecipientStateMachine recipient{checked_cast<ReshardingRecipientService*>(_service),
                                    doc,
                                    std::make_unique<ExternalStateForTest>(),
                                    getServiceContext()};

    auto opCtx = makeOperationContext();
    ASSERT_FALSE(recipient.readDurableSnapshotForTest(opCtx.get()));
}

class ReshardingRecipientServiceSingleThreadTest : public ReshardingRecipientServiceTest {
private:
    unittest::ServerParameterGuard _maxThreadCount{"reshardingRecipientServiceMaxThreadCount", 1};
};

TEST_F(ReshardingRecipientServiceSingleThreadTest,
       StepDownDuringCloningJoinsDataReplicationOnlyAfterItsCleanupExecutorWorkRuns) {
    auto state = std::make_shared<CleanupExecutorDependentState>();
    externalState()->makeDataReplicationDependOnCleanupExecutor(state);
    PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                      RecipientStateEnum::kBuildingIndex};

    auto doc = makeRecipientDocument(makeBasicTestOptions().front());
    auto opCtx = makeOperationContext();
    RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
    auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());
    notifyToStartCloning(opCtx.get(), *recipient, doc);
    stateTransitionsGuard.wait(RecipientStateEnum::kBuildingIndex);

    stepDown();
    ASSERT_EQ(recipient->getCompletionFuture().getNoThrow(),
              ErrorCodes::InterruptedDueToReplStateChange);
    ASSERT_FALSE(state->joinedWithCleanupWorkPending.getFuture().get());
}

// Returns how many of the captured tripwires report a violation of 'rule'.
size_t countTripwiresReporting(const unittest::LogCaptureGuard& logs, const std::string& rule) {
    constexpr int kTripwireAssertionId = 4457000;
    size_t count = 0;
    for (const auto& line : logs.getBSON()) {
        if (line.getIntField("id") != kTripwireAssertionId) {
            continue;
        }

        const std::string_view errmsg =
            line.getObjectField("attr").getObjectField("error").getStringField("errmsg");
        if (errmsg.find(rule) != std::string::npos) {
            ++count;
        }
    }
    return count;
}

// Runs the recipient with transition validation enabled. Every transition is checked against the
// persisted document before it is written.
class ReshardingRecipientServiceValidationTest : public ReshardingRecipientServiceTest {
public:
    struct StartedRecipient {
        ReshardingRecipientDocument doc;
        ServiceContext::UniqueOperationContext opCtx;
        std::shared_ptr<RecipientStateMachine> recipient;
    };

    // Creates a recipient document for 'testOptions', inserts it, and starts a recipient on it.
    StartedRecipient startRecipient(const TestOptions& testOptions) {
        auto doc = makeRecipientDocument(testOptions);
        auto opCtx = makeOperationContext();
        RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
        auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());
        return {std::move(doc), std::move(opCtx), std::move(recipient)};
    }

    // Edits the persisted recipient document directly, bypassing the state machine.
    void updatePersistedRecipientDocument(OperationContext* opCtx, const BSONObj& update) {
        DBDirectClient client(opCtx);
        client.update(NamespaceString::kRecipientReshardingOperationsNamespace, BSONObj{}, update);
    }

    // Removes the clone timestamp from the persisted document, so transition checks violate the
    // hasCloneTimestamp rule.
    void dropPersistedCloneTimestamp(OperationContext* opCtx,
                                     const ReshardingRecipientDocument& recipientDoc) {
        updatePersistedRecipientDocument(
            opCtx,
            BSON("$unset" << BSON(ReshardingRecipientDocument::kCloneTimestampFieldName << "")));
        ASSERT_FALSE(getPersistedRecipientDocument(opCtx, recipientDoc.getReshardingUUID())
                         .getCloneTimestamp());
    }

    // Checks that the recipient is in kError because the pre-check failed on 'violatedRule'.
    void assertAbortedByPreCheck(OperationContext* opCtx,
                                 const ReshardingRecipientDocument& recipientDoc,
                                 const std::string& violatedRule) {
        auto persisted = getPersistedRecipientDocument(opCtx, recipientDoc.getReshardingUUID());
        ASSERT_EQ(persisted.getMutableState().getState(), RecipientStateEnum::kError);
        auto abortReason = persisted.getMutableState().getAbortReason();
        ASSERT(abortReason);
        ASSERT_EQ(abortReason->getIntField("code"), ErrorCodes::ReshardingPreconditionFailure);
        ASSERT_STRING_CONTAINS(std::string{abortReason->getStringField("errmsg")}, violatedRule);
    }

    // Drives the recipient through cloning, applying and strict consistency, then sends the commit
    // notification. Does not wait for the recipient to finish.
    void driveToCommitting(OperationContext* opCtx,
                           RecipientStateMachine& recipient,
                           const ReshardingRecipientDocument& recipientDoc) {
        notifyToStartCloning(opCtx, recipient, recipientDoc);
        awaitChangeStreamsMonitorStarted(opCtx, recipient, recipientDoc);
        notifyCriticalSectionStarted(opCtx, recipient, recipientDoc);

        ASSERT_OK(recipient.awaitInStrictConsistencyOrError().getNoThrow());
        awaitChangeStreamsMonitorCompleted(opCtx, recipient, recipientDoc);
        notifyReshardingCommitting(opCtx, recipient, recipientDoc);
    }

    void abortAndCheckCleanup(OperationContext* opCtx, RecipientStateMachine& recipient) {
        recipient.abort(false);
        ASSERT_OK(recipient.getCompletionFuture().getNoThrow());
        checkRecipientDocumentRemoved(opCtx);
    }
};

TEST_F(ReshardingRecipientServiceValidationTest, TransitionsAreNotCheckedWhileTheFeatureFlagIsOff) {
    unittest::ServerParameterGuard validationsOff{
        "featureFlagReshardingPrePostConditionsValidations", false};
    auto pause = globalFailPointRegistry().find("reshardingPauseRecipientBeforeCloning");
    auto timesEntered = pause->setMode(FailPoint::alwaysOn);
    auto [doc, opCtx, recipient] = startRecipient(makeBasicTestOptions().front());
    notifyToStartCloning(opCtx.get(), *recipient, doc);

    // With checks on, losing the clone timestamp would abort the recipient at its next transition.
    pause->waitForTimesEntered(timesEntered + 1);
    dropPersistedCloneTimestamp(opCtx.get(), doc);
    pause->setMode(FailPoint::off);

    driveToCommitting(opCtx.get(), *recipient, doc);
    ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
}

TEST_F(ReshardingRecipientServiceValidationTest,
       TransitionsOfAnOperationWithoutAVersionContextAreNotChecked) {
    // The feature flag can't be evaluated without VersionContext, so transitions should go
    // unchecked instead of failing. Skip building indexes because that step requires it too.
    auto testOptions = makeBasicTestOptions().front();
    testOptions.skipBuildingIndexes = true;
    auto doc = makeRecipientDocument(testOptions);

    // Remove the operation's VersionContext.
    auto metadata = doc.getCommonReshardingMetadata();
    metadata.setForwardableOpMetadata(ForwardableOperationMetadata{});
    doc.setCommonReshardingMetadata(std::move(metadata));

    auto pause = globalFailPointRegistry().find("reshardingPauseRecipientBeforeCloning");
    auto timesEntered = pause->setMode(FailPoint::alwaysOn);

    auto opCtx = makeOperationContext();
    RecipientStateMachine::insertStateDocument(opCtx.get(), doc);
    auto recipient = RecipientStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());
    notifyToStartCloning(opCtx.get(), *recipient, doc);

    // With checks on, losing the clone timestamp would abort the recipient at its next transition.
    pause->waitForTimesEntered(timesEntered + 1);
    dropPersistedCloneTimestamp(opCtx.get(), doc);
    pause->setMode(FailPoint::off);

    driveToCommitting(opCtx.get(), *recipient, doc);
    ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
}

TEST_F(ReshardingRecipientServiceValidationTest,
       PreCheckViolationEnteringCreatingCollectionAbortsThroughError) {
    unittest::TassertGuard expectOneTripwire(1);
    auto [doc, opCtx, recipient] = startRecipient(makeBasicTestOptions().front());

    // Give the recipient a clone timestamp that is lower than the donors' highest
    // minFetchTimestamp.
    auto donorShards = doc.getDonorShards();
    for (unsigned i = 0; i < donorShards.size(); ++i) {
        donorShards[i].setMinFetchTimestamp(Timestamp{10 + i, i});
    }
    recipient->onCoordinatorStateAdvanced(
        CoordinatorStateEnum::kCloning,
        RecipientStateMachine::CloneDetails{
            Timestamp{10, 0}, approxDocumentsToCopy, approxBytesToCopy, donorShards});

    ASSERT_OK(recipient->awaitInStrictConsistencyOrError().getNoThrow());
    assertAbortedByPreCheck(opCtx.get(), doc, "cloneTimestampIsHighestMinFetchTimestamp");
    abortAndCheckCleanup(opCtx.get(), *recipient);
}

TEST_F(ReshardingRecipientServiceValidationTest,
       PreCheckViolationEnteringApplyingAbortsThroughError) {
    unittest::TassertGuard expectOneTripwire(1);
    auto pause = globalFailPointRegistry().find("reshardingPauseRecipientBeforeBuildingIndex");
    auto timesEntered = pause->setMode(FailPoint::alwaysOn);

    auto testOptions = makeBasicTestOptions().front();
    testOptions.performVerification = true;
    auto [doc, opCtx, recipient] = startRecipient(testOptions);
    notifyToStartCloning(opCtx.get(), *recipient, doc);

    pause->waitForTimesEntered(timesEntered + 1);
    // Insert a monitor into the document before the recipient enters kApplying to simulate a
    // pre-existing change streams monitor.
    const ChangeStreamsMonitorContext strayMonitor{Timestamp(5, 1), 0};
    updatePersistedRecipientDocument(
        opCtx.get(),
        BSON("$set" << BSON(ReshardingRecipientDocument::kChangeStreamsMonitorFieldName
                            << strayMonitor.toBSON())));
    pause->setMode(FailPoint::off);

    ASSERT_OK(recipient->awaitInStrictConsistencyOrError().getNoThrow());
    assertAbortedByPreCheck(opCtx.get(), doc, "noChangeStreamsMonitorYet");
    abortAndCheckCleanup(opCtx.get(), *recipient);
}

TEST_F(ReshardingRecipientServiceValidationTest,
       PreCheckViolationEnteringStrictConsistencyAbortsThroughError) {
    unittest::TassertGuard expectOneTripwire(1);
    auto pause =
        globalFailPointRegistry().find("reshardingPauseRecipientBeforeEnteringStrictConsistency");
    auto timesEntered = pause->setMode(FailPoint::alwaysOn);

    auto [doc, opCtx, recipient] = startRecipient(makeBasicTestOptions().front());
    notifyToStartCloning(opCtx.get(), *recipient, doc);

    // Break the document right before the transition into kStrictConsistency.
    pause->waitForTimesEntered(timesEntered + 1);
    dropPersistedCloneTimestamp(opCtx.get(), doc);
    pause->setMode(FailPoint::off);

    ASSERT_OK(recipient->awaitInStrictConsistencyOrError().getNoThrow());
    assertAbortedByPreCheck(opCtx.get(), doc, "hasCloneTimestamp");
    abortAndCheckCleanup(opCtx.get(), *recipient);
}

TEST_F(ReshardingRecipientServiceValidationTest, PreCheckReadsAtLocalReadConcern) {
    // Fires when a read opens a transaction on the majority committed snapshot.
    FailPointEnableBlock majorityReads("hangBeforeMajorityReadTransactionStarted");

    auto [doc, opCtx, recipient] = startRecipient(makeBasicTestOptions().front());
    driveToCommitting(opCtx.get(), *recipient, doc);

    ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    ASSERT_EQ(majorityReads.wait(0), 0);
}

TEST_F(ReshardingRecipientServiceValidationTest,
       PreCheckViolationEnteringErrorOnlyFiresTheTripwire) {
    unittest::TassertGuard expectOneTripwire(1);
    unittest::LogCaptureGuard logs;

    // Fail the recipient in kCloning. Just before it moves to kError, make the persisted state
    // disagree with the in-memory state so the check on that transition fails.
    externalState()->runBeforeSimulatedError([this](OperationContext* opCtx) {
        updatePersistedRecipientDocument(
            opCtx,
            BSON("$set" << BSON("mutableState.state"
                                << idl::serialize(RecipientStateEnum::kCreatingCollection))));
    });
    runUnrecoverableErrorTest(
        makeBasicTestOptions().front(), RecipientStateEnum::kCloning, kMakeDataReplication);

    ASSERT_EQ(countTripwiresReporting(logs, "persistedStateMatchesInMemory"), 1U);
}

TEST_F(ReshardingRecipientServiceValidationTest,
       PreCheckViolationEnteringDoneOnlyFiresTheTripwire) {
    unittest::TassertGuard expectOneTripwire(1);
    unittest::LogCaptureGuard logs;

    auto pause = globalFailPointRegistry().find("reshardingPauseRecipientBeforeCleanup");
    auto timesEntered = pause->setMode(FailPoint::alwaysOn);

    auto [doc, opCtx, recipient] = startRecipient(makeBasicTestOptions().front());
    driveToCommitting(opCtx.get(), *recipient, doc);

    pause->waitForTimesEntered(timesEntered + 1);
    // Make the persisted state differ from the recipient's in-memory state.
    updatePersistedRecipientDocument(opCtx.get(),
                                     BSON("$set" << BSON("mutableState.state" << idl::serialize(
                                                             RecipientStateEnum::kApplying))));
    pause->setMode(FailPoint::off);

    // The recipient should finish regardless.
    ASSERT_OK(recipient->getCompletionFuture().getNoThrow());
    checkRecipientDocumentRemoved(opCtx.get());

    ASSERT_EQ(countTripwiresReporting(logs, "persistedStateMatchesInMemory"), 1U);
}

using ReshardingRecipientServiceValidationDeathTest = ReshardingRecipientServiceValidationTest;
DEATH_TEST_REGEX_F(ReshardingRecipientServiceValidationDeathTest,
                   PreCheckFailsWhenRecipientDocumentIsMissing,
                   "Tripwire assertion.*Recipient document not found when validating its "
                   "transition") {
    auto pause = globalFailPointRegistry().find("reshardingPauseRecipientBeforeCloning");
    auto timesEntered = pause->setMode(FailPoint::alwaysOn);

    auto [doc, opCtx, recipient] = startRecipient(makeBasicTestOptions().front());
    notifyToStartCloning(opCtx.get(), *recipient, doc);

    // Remove the document before the recipient's next transition.
    pause->waitForTimesEntered(timesEntered + 1);
    DBDirectClient client(opCtx.get());
    client.remove(NamespaceString::kRecipientReshardingOperationsNamespace, BSONObj{});
    pause->setMode(FailPoint::off);

    ASSERT_OK(recipient->awaitInStrictConsistencyOrError().getNoThrow());
}

}  // namespace
}  // namespace mongo
