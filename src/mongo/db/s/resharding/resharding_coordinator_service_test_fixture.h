// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/feature_compatibility_version_document_gen.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/global_catalog/type_collection.h"
#include "mongo/db/op_observer/op_observer_registry.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/repl/member_state.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/wait_for_majority_service.h"
#include "mongo/db/s/resharding/resharding_coordinator.h"
#include "mongo/db/s/resharding/resharding_coordinator_service.h"
#include "mongo/db/s/resharding/resharding_coordinator_service_external_state.h"
#include "mongo/db/s/resharding/resharding_op_observer.h"
#include "mongo/db/s/resharding/resharding_service_test_helpers.h"
#include "mongo/db/s/resharding/resharding_util.h"
#include "mongo/db/s/resharding/shardsvr_resharding_commands_gen.h"
#include "mongo/db/s/transaction_coordinator_service.h"
#include "mongo/db/server_options.h"
#include "mongo/db/session/logical_session_cache.h"
#include "mongo/db/session/logical_session_cache_noop.h"
#include "mongo/db/session/session_catalog_mongod.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/sharding_environment/config_server_test_fixture.h"
#include "mongo/executor/mock_async_rpc.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/platform/atomic_word.h"
#include "mongo/s/async_rpc_shard_targeter.h"
#include "mongo/s/request_types/abort_reshard_collection_gen.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/unittest/assert.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/uuid.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <boost/optional.hpp>

namespace mongo {
namespace resharding_coordinator_test {

class ExternalStateForTest : public ReshardingCoordinatorExternalState {
public:
    struct Options {
        std::map<ShardId, int64_t> documentsToCopy;
        std::map<ShardId, int64_t> documentsDelta;
        boost::optional<ErrorCodes::Error> getDocumentsToCopyErrorCode;
        boost::optional<ErrorCodes::Error> getDocumentsDeltaErrorCode;
        boost::optional<ErrorCodes::Error> verifyClonedErrorCode;
        boost::optional<ErrorCodes::Error> verifyFinalErrorCode;
        bool blockInGetDocumentsToCopy = false;
        bool blockInGetDocumentsDelta = false;
    };

    enum class ExternalFunction {
        kGetDocumentsDeltaFromDonors,
    };

    explicit ExternalStateForTest(Options options)
        : ReshardingCoordinatorExternalState(), _options(std::move(options)) {}

    /**
     * Participants to synthesize for 'reshardingUUID' before its coordinator document has any.
     */
    void setParticipants(const UUID& reshardingUUID,
                         std::vector<ShardId> donorShardIds,
                         std::vector<ShardId> recipientShardIds) {
        std::lock_guard lk(_mutex);
        _participants.insert_or_assign(
            reshardingUUID, Participants{std::move(donorShardIds), std::move(recipientShardIds)});
    }

    ParticipantShardsAndChunks calculateParticipantShardsAndChunks(
        OperationContext* opCtx,
        const ReshardingCoordinatorDocument& coordinatorDoc,
        std::vector<ReshardingZoneType> zones) override {
        std::vector<ChunkType> initialChunks;
        auto version = calculateChunkVersionForInitialChunks(opCtx);

        if (const auto& chunks = coordinatorDoc.getPresetReshardedChunks()) {
            for (const auto& reshardedChunk : *chunks) {
                initialChunks.emplace_back(
                    coordinatorDoc.getReshardingUUID(),
                    ChunkRange{reshardedChunk.getMin(), reshardedChunk.getMax()},
                    version,
                    reshardedChunk.getRecipientShardId());
                version.incMinor();
            }
        }
        // The document has no participants before preparing-to-donate, so synthesize them.
        const auto participants = [&] {
            std::lock_guard lk(_mutex);
            auto it = _participants.find(coordinatorDoc.getReshardingUUID());
            return it != _participants.end() ? it->second : Participants{};
        }();
        auto donorShards = coordinatorDoc.getDonorShards();
        if (donorShards.empty()) {
            for (const auto& shardId : participants.donorShardIds) {
                donorShards.emplace_back(shardId, DonorShardContext{});
            }
        }
        auto recipientShards = coordinatorDoc.getRecipientShards();
        if (recipientShards.empty()) {
            for (const auto& shardId : participants.recipientShardIds) {
                recipientShards.emplace_back(shardId, RecipientShardContext{});
            }
        }

        return ParticipantShardsAndChunks{
            std::move(donorShards), std::move(recipientShards), initialChunks};
    }

    bool searchIndexExistsForCollection(OperationContext* opCtx,
                                        const NamespaceString& nss) override {
        if (_searchIndexResults.empty()) {
            return _searchIndexDefaultResult;
        }
        auto result = std::move(_searchIndexResults.front());
        _searchIndexResults.erase(_searchIndexResults.begin());
        return uassertStatusOK(result);
    }

    void pushSearchIndexResult(bool result) {
        _searchIndexResults.push_back(result);
    }

    void pushSearchIndexError(ErrorCodes::Error errorCode) {
        _searchIndexResults.push_back(
            Status{errorCode, "Failing call to searchIndexExistsForCollection"});
    }

    void pushResumeMigrationsError(ErrorCodes::Error errorCode) {
        _resumeMigrationsErrors.push_back(errorCode);
    }

    std::map<ShardId, int64_t> getDocumentsToCopyFromDonors(
        OperationContext* opCtx,
        const std::shared_ptr<executor::TaskExecutor>&,
        CancellationToken,
        const UUID&,
        const NamespaceString&,
        const Timestamp&,
        const std::map<ShardId, ShardVersion>& shardVersions) override {
        if (_options.getDocumentsToCopyErrorCode) {
            uasserted(*_options.getDocumentsToCopyErrorCode, "Failing call to getDocumentsToCopy.");
        }

        if (_options.blockInGetDocumentsToCopy) {
            std::unique_lock lk(_mutex);
            _hasBlockedInGetDocumentsToCopy = true;
            _blockedInGetDocumentsToCopyCV.notify_all();
            opCtx->waitForConditionOrInterrupt(_blockInGetDocumentsToCopyCV, lk, [this] {
                return !_doKeepBlockingInGetDocumentsToCopy;
            });
        }

        std::map<ShardId, int64_t> docsToCopy;
        for (const auto& [shardId, _] : shardVersions) {
            auto it = _options.documentsToCopy.find(shardId);
            ASSERT(it != _options.documentsToCopy.end());
            docsToCopy.emplace(shardId, it->second);
        }
        return docsToCopy;
    }

    std::map<ShardId, int64_t> getDocumentsDeltaFromDonors(
        OperationContext* opCtx,
        const std::shared_ptr<executor::TaskExecutor>&,
        CancellationToken,
        const UUID&,
        const NamespaceString&,
        const std::vector<ShardId>& shardIds) override {
        _maybeThrowErrorForFunction(opCtx, ExternalFunction::kGetDocumentsDeltaFromDonors);
        if (_options.getDocumentsDeltaErrorCode) {
            uasserted(*_options.getDocumentsDeltaErrorCode, "Failing call to getDocumentsDelta");
        }

        if (_options.blockInGetDocumentsDelta) {
            std::unique_lock lk(_mutex);
            _hasBlockedInGetDocumentsDelta = true;
            _blockedInGetDocumentsDeltaCV.notify_all();
            opCtx->waitForConditionOrInterrupt(_blockInGetDocumentsDeltaCV, lk, [this] {
                return !_doKeepBlockingInGetDocumentsDelta;
            });
        }

        std::map<ShardId, int64_t> docsDelta;
        for (const auto& shardId : shardIds) {
            auto it = _options.documentsDelta.find(shardId);
            ASSERT(it != _options.documentsDelta.end());
            docsDelta.emplace(shardId, it->second);
        }
        return docsDelta;
    }

    std::map<ShardId, int64_t> getDocumentsDeltaFromRecipients(
        OperationContext* opCtx,
        const std::shared_ptr<executor::TaskExecutor>&,
        CancellationToken,
        const UUID&,
        const NamespaceString&,
        const std::vector<ShardId>& shardIds) override {
        std::map<ShardId, int64_t> docsDelta;
        for (const auto& shardId : shardIds) {
            auto it = _options.documentsDelta.find(shardId);
            if (it != _options.documentsDelta.end()) {
                docsDelta.emplace(shardId, it->second);
            } else {
                docsDelta.emplace(shardId, 0);
            }
        }
        return docsDelta;
    }

    void verifyClonedCollection(OperationContext*,
                                const std::shared_ptr<executor::TaskExecutor>&,
                                CancellationToken,
                                const ReshardingCoordinatorDocument&) override {
        if (_options.verifyClonedErrorCode) {
            uasserted(*_options.verifyClonedErrorCode, "Failing cloned collection verification");
        }
        _verifyClonedCollectionCallCount.fetch_add(1);
    }

    int getVerifyClonedCollectionCallCount() const {
        return _verifyClonedCollectionCallCount.load();
    }

    void verifyFinalCollection(OperationContext*, const ReshardingCoordinatorDocument&) override {
        if (_options.verifyFinalErrorCode) {
            uasserted(*_options.verifyFinalErrorCode, "Failing final collection verification");
        }
    }

    void stopMigrations(OperationContext* opCtx,
                        const NamespaceString& nss,
                        const UUID&,
                        ReshardingAuthoritativeMetadataAccessLevelEnum,
                        std::function<OperationSessionInfo()>) override {
        DBDirectClient client(opCtx);
        client.update(
            NamespaceString::kConfigsvrCollectionsNamespace,
            BSON(CollectionType::kNssFieldName
                 << NamespaceStringUtil::serialize(nss, SerializationContext::stateDefault())),
            BSON("$set" << BSON(CollectionType::kAllowChunkOperationsFieldName << false)));
    }

    void resumeMigrations(OperationContext* opCtx,
                          const NamespaceString& nss,
                          ReshardingAuthoritativeMetadataAccessLevelEnum,
                          std::function<OperationSessionInfo()>) override {
        if (!_resumeMigrationsErrors.empty()) {
            auto errorCode = _resumeMigrationsErrors.front();
            _resumeMigrationsErrors.erase(_resumeMigrationsErrors.begin());
            uasserted(errorCode, "Simulating resumeMigrations failure");
        }

        DBDirectClient client(opCtx);
        client.update(NamespaceString::kConfigsvrCollectionsNamespace,
                      BSON(CollectionType::kNssFieldName << NamespaceStringUtil::serialize(
                               nss, SerializationContext::stateDefault())),
                      BSON("$unset" << BSON(CollectionType::kAllowChunkOperationsFieldName << "")));
    }

    std::unique_ptr<CausalityBarrier> buildCausalityBarrier(std::vector<ShardId>,
                                                            std::shared_ptr<executor::TaskExecutor>,
                                                            CancellationToken) override {
        _causalityBarrierInvokeCount.fetch_add(1);
        class BarrierForTest : public CausalityBarrier {
        public:
            explicit BarrierForTest(ExternalStateForTest* externalState)
                : _externalState(externalState) {}

            // Unit tests have no shard servers, so the retryable write is omitted and only a
            // failure of the barrier is simulated.
            void perform(OperationContext*, const OperationSessionInfo&) override {
                _externalState->_maybeThrowQueuedCausalityBarrierError();
            }

        private:
            ExternalStateForTest* const _externalState;
        };
        return std::make_unique<BarrierForTest>(this);
    }

    int getCausalityBarrierInvokeCount() const {
        return _causalityBarrierInvokeCount.load();
    }

    void throwUnrecoverableErrorIn(CoordinatorStateEnum phase, ExternalFunction func) {
        _errorFunction = std::make_tuple(phase, func);
    }

    /**
     * Fails the next causality barrier with 'errorCode'. Each call queues one more failure, so an
     * error that is retried successfully can be simulated by queuing a retryable one.
     */
    void pushCausalityBarrierError(ErrorCodes::Error errorCode) {
        std::lock_guard lk(_mutex);
        _causalityBarrierErrors.push_back(errorCode);
    }

    void waitUntilBlockedInGetDocumentsToCopy(OperationContext* opCtx) {
        std::unique_lock lk(_mutex);
        opCtx->waitForConditionOrInterrupt(
            _blockedInGetDocumentsToCopyCV, lk, [this] { return _hasBlockedInGetDocumentsToCopy; });
    }

    void unblockGetDocumentsToCopy() {
        std::lock_guard lk(_mutex);
        _doKeepBlockingInGetDocumentsToCopy = false;
        _blockInGetDocumentsToCopyCV.notify_all();
    }

    void waitUntilBlockedInGetDocumentsDelta(OperationContext* opCtx) {
        std::unique_lock lk(_mutex);
        opCtx->waitForConditionOrInterrupt(
            _blockedInGetDocumentsDeltaCV, lk, [this] { return _hasBlockedInGetDocumentsDelta; });
    }

    void unblockGetDocumentsDelta() {
        std::lock_guard lk(_mutex);
        _doKeepBlockingInGetDocumentsDelta = false;
        _blockInGetDocumentsDeltaCV.notify_all();
    }

private:
    struct Participants {
        std::vector<ShardId> donorShardIds;
        std::vector<ShardId> recipientShardIds;
    };

    Options _options;

    std::atomic<int> _causalityBarrierInvokeCount{0};

    boost::optional<std::tuple<CoordinatorStateEnum, ExternalFunction>> _errorFunction =
        boost::none;

    std::atomic<int> _verifyClonedCollectionCallCount{0};

    std::mutex _mutex;
    stdx::unordered_map<UUID, Participants, UUID::Hash> _participants;
    stdx::condition_variable _blockInGetDocumentsToCopyCV;
    bool _doKeepBlockingInGetDocumentsToCopy = true;
    stdx::condition_variable _blockedInGetDocumentsToCopyCV;
    bool _hasBlockedInGetDocumentsToCopy = false;
    stdx::condition_variable _blockInGetDocumentsDeltaCV;
    bool _doKeepBlockingInGetDocumentsDelta = true;
    stdx::condition_variable _blockedInGetDocumentsDeltaCV;
    bool _hasBlockedInGetDocumentsDelta = false;

    std::vector<StatusWith<bool>> _searchIndexResults;
    bool _searchIndexDefaultResult{false};

    std::vector<ErrorCodes::Error> _resumeMigrationsErrors;

    std::deque<ErrorCodes::Error> _causalityBarrierErrors;

    void _maybeThrowQueuedCausalityBarrierError() {
        ErrorCodes::Error errorCode;
        {
            std::lock_guard lk(_mutex);
            if (_causalityBarrierErrors.empty()) {
                return;
            }
            errorCode = _causalityBarrierErrors.front();
            _causalityBarrierErrors.pop_front();
        }
        uasserted(errorCode, "Simulating causality barrier failure");
    }

    CoordinatorStateEnum _getCurrentPhaseOnDisk(OperationContext* opCtx) {
        DBDirectClient client(opCtx);
        auto doc = client.findOne(NamespaceString::kConfigReshardingOperationsNamespace, BSONObj{});
        IDLParserContext errCtx("reshardingCoordFromTest");
        return ReshardingCoordinatorDocument::parse(doc, errCtx).getState();
    }

    void _maybeThrowErrorForFunction(OperationContext* opCtx, ExternalFunction func) {
        if (_errorFunction) {
            auto [expectedPhase, expectedFunction] = *_errorFunction;
            if (_getCurrentPhaseOnDisk(opCtx) == expectedPhase && func == expectedFunction) {
                uasserted(ErrorCodes::InternalError, "Simulating unrecoverable error for testing");
            }
        }
    }
};

class ReshardingCoordinatorServiceForTest : public ReshardingCoordinatorService {
public:
    ReshardingCoordinatorServiceForTest(ServiceContext* serviceContext,
                                        std::shared_ptr<ExternalStateForTest> externalState)
        : ReshardingCoordinatorService(serviceContext),
          _serviceContext(serviceContext),
          _externalState(std::move(externalState)) {}

    std::shared_ptr<PrimaryOnlyService::Instance> constructInstance(BSONObj initialState) override {
        return std::make_shared<ReshardingCoordinator>(
            this,
            ReshardingCoordinatorDocument::parse(initialState,
                                                 IDLParserContext("ReshardingCoordinatorStateDoc")),
            _externalState,
            _serviceContext);
    }

private:
    ServiceContext* _serviceContext;
    std::shared_ptr<ExternalStateForTest> _externalState;
};

/**
 * Wraps a delegate AsyncRPCRunner and asserts that every command sent by the
 * ReshardingCoordinator carries both `lsid` and `txnNumber` (i.e. OperationSessionInfo),
 * which are required for replay protection.
 *
 * It also records the commands the coordinator sends to shards, for tests to inspect: how many
 * clone and initialize commands were sent, and which shards were sent an abort.
 * failCommandOnShard() makes a command sent to a given shard fail instead of being delivered.
 */
class OsiCheckingAsyncRPCRunner : public async_rpc::detail::AsyncRPCRunner {
public:
    explicit OsiCheckingAsyncRPCRunner(std::unique_ptr<async_rpc::detail::AsyncRPCRunner> inner)
        : _inner(std::move(inner)) {}

    ExecutorFuture<async_rpc::detail::AsyncRPCInternalResponse> _sendCommand(
        std::shared_ptr<executor::TaskExecutor> exec,
        CancellationToken token,
        OperationContext* opCtx,
        async_rpc::Targeter* targeter,
        const TargetingMetadata& targetingMetadata,
        const DatabaseName& dbName,
        BSONObj cmdBSON,
        BatonHandle baton,
        boost::optional<UUID> clientOperationKey) final {
        auto cmdName = cmdBSON.firstElementFieldNameStringData();
        if (cmdName == ShardsvrReshardRecipientClone::kCommandName) {
            _recipientCloneCommandCount.fetchAndAdd(1);
        }
        if (cmdName == ShardsvrReshardDonorInitialize::kCommandName) {
            _donorInitializeCommandCount.fetchAndAdd(1);
        }
        if (cmdName == ShardsvrReshardRecipientInitialize::kCommandName) {
            _recipientInitializeCommandCount.fetchAndAdd(1);
        }
        if (cmdName == ShardsvrAbortReshardCollection::kCommandName) {
            _abortCommandCount.fetchAndAdd(1);
        }
        ASSERT(cmdBSON.hasField("lsid"))
            << "ReshardingCoordinator RPC '" << cmdName << "' missing lsid (OSI)";
        ASSERT(cmdBSON.hasField("txnNumber"))
            << "ReshardingCoordinator RPC '" << cmdName << "' missing txnNumber (OSI)";

        if (auto error = _recordAbortTargetAndMaybeFail(cmdName, targeter)) {
            // The shard does not receive the command: fail it the way the real runner does, with
            // a RemoteCommandExecutionError that wraps the injected error.
            return ExecutorFuture<void>(exec).then(
                [error = std::move(*error)]() -> async_rpc::detail::AsyncRPCInternalResponse {
                    const HostAndPort target("localhost", serverGlobalParams.port);
                    const auto reply = BSON("ok" << 0 << "code" << static_cast<int>(error.code())
                                                 << "errmsg" << error.reason());
                    uassertStatusOK(async_rpc::detail::makeErrorIfNeeded(
                        executor::RemoteCommandResponse(target, reply, Microseconds(1))));
                    MONGO_UNREACHABLE;
                });
        }

        return _inner->_sendCommand(std::move(exec),
                                    std::move(token),
                                    opCtx,
                                    targeter,
                                    targetingMetadata,
                                    dbName,
                                    std::move(cmdBSON),
                                    std::move(baton),
                                    clientOperationKey);
    }

    int getRecipientCloneCommandCount() const {
        return _recipientCloneCommandCount.load();
    }

    int getDonorInitializeCommandCount() const {
        return _donorInitializeCommandCount.load();
    }

    int getRecipientInitializeCommandCount() const {
        return _recipientInitializeCommandCount.load();
    }

    /**
     * Returns the shards targeted by abort commands.
     */
    std::set<ShardId> getAbortTargetShards() const {
        std::lock_guard lk(_mutex);
        return _abortTargetShards;
    }

    /**
     * Fails the commands named 'cmdName' sent to 'shardId' with 'error' instead of delivering them.
     * A retryable 'error' makes the coordinator keep retrying the command.
     */
    void failCommandOnShard(std::string_view cmdName, const ShardId& shardId, Status error) {
        tassert(13994900, "Cannot fail a command with an OK status", !error.isOK());
        std::lock_guard lk(_mutex);
        _commandFailures.insert_or_assign({std::string{cmdName}, shardId}, std::move(error));
    }

    void clearCommandFailures() {
        std::lock_guard lk(_mutex);
        _commandFailures.clear();
    }

    int getAbortCommandCount() const {
        return _abortCommandCount.load();
    }

private:
    /**
     * Records the shard an abort command is sent to. Returns the error to respond with if the
     * command is to be failed.
     */
    boost::optional<Status> _recordAbortTargetAndMaybeFail(std::string_view cmdName,
                                                           async_rpc::Targeter* targeter) {
        auto shardTargeter = dynamic_cast<async_rpc::ShardIdTargeter*>(targeter);
        if (!shardTargeter) {
            return boost::none;
        }
        const auto& shardId = shardTargeter->getShardId();

        std::lock_guard lk(_mutex);
        if (cmdName == ShardsvrAbortReshardCollection::kCommandName) {
            _abortTargetShards.insert(shardId);
        }
        if (auto it = _commandFailures.find({std::string{cmdName}, shardId});
            it != _commandFailures.end()) {
            return it->second;
        }
        return boost::none;
    }

    std::unique_ptr<async_rpc::detail::AsyncRPCRunner> _inner;
    AtomicWord<int> _recipientCloneCommandCount{0};
    AtomicWord<int> _donorInitializeCommandCount{0};
    AtomicWord<int> _recipientInitializeCommandCount{0};

    mutable std::mutex _mutex;
    std::set<ShardId> _abortTargetShards;
    std::map<std::pair<std::string, ShardId>, Status> _commandFailures;
    AtomicWord<int> _abortCommandCount{0};
};

/**
 * Provenance-agnostic base fixture for reshardingCoordinator tests.
 */
class ReshardingCoordinatorServiceTestCommon : public ConfigServerTestFixture {
public:
    bool shouldSetupTransportLayer() const override {
        return true;
    }

    using CoordinatorStateTransitionController =
        resharding_service_test_helpers::StateTransitionController<CoordinatorStateEnum>;
    using OpObserverForTest = resharding_service_test_helpers::
        StateTransitionControllerOpObserver<CoordinatorStateEnum, ReshardingCoordinatorDocument>;

    virtual std::vector<ShardId> getShardIds() const = 0;
    virtual ExternalStateForTest::Options getExternalStateOptions() const = 0;

    std::unique_ptr<repl::PrimaryOnlyService> makeService(
        ServiceContext* serviceContext, std::shared_ptr<ExternalStateForTest> externalState) {
        async_rpc::detail::AsyncRPCRunner::set(
            serviceContext,
            std::make_unique<OsiCheckingAsyncRPCRunner>(
                std::make_unique<async_rpc::NoopMockAsyncRPCRunner>()));
        return std::make_unique<ReshardingCoordinatorServiceForTest>(serviceContext, externalState);
    }

    void setUp() override {
        ConfigServerTestFixture::setUp();

        // Creating a resharding coordinator checks whether an FCV transition is in progress, which
        // requires a global FCV document to be set.
        // TODO(SERVER-131381): Review/rework this logic to avoid relying on FCV internals
        FeatureCompatibilityVersionDocument fcvDoc;
        // (Generic FCV reference): Required test only setup.
        fcvDoc.setVersion(multiversion::GenericFCV::kLatest);
        serverGlobalParams.mutableFCV.setVersionFromFCVDocument(fcvDoc);

        std::vector<ShardType> shards;
        for (const auto& id : getShardIds()) {
            ShardType s;
            s.setName(id.toString());
            s.setHost(id.toString() + ":1234");
            shards.push_back(std::move(s));
        }
        setupShards(shards);

        auto opCtx = operationContext();
        DBDirectClient client(opCtx);
        client.createCollection(NamespaceString::kSessionTransactionsTableNamespace);
        client.createIndexes(NamespaceString::kSessionTransactionsTableNamespace,
                             {MongoDSessionCatalog::getConfigTxnPartialIndexSpec()});
        client.createCollection(NamespaceString::kConfigReshardingOperationsNamespace);
        client.createCollection(NamespaceString::kConfigsvrCollectionsNamespace);

        LogicalSessionCache::set(getServiceContext(), std::make_unique<LogicalSessionCacheNoop>());
        TransactionCoordinatorService::get(opCtx)->initializeIfNeeded(opCtx, /*term=*/1);

        _controller = std::make_shared<CoordinatorStateTransitionController>();
        WaitForMajorityService::get(getServiceContext()).startup(getServiceContext());
        repl::createOplog(opCtx);

        _opObserverRegistry =
            dynamic_cast<OpObserverRegistry*>(getServiceContext()->getOpObserver());
        invariant(_opObserverRegistry);

        _opObserverRegistry->addObserver(std::make_unique<ReshardingOpObserver>());
        _opObserverRegistry->addObserver(std::make_unique<OpObserverForTest>(
            _controller,
            NamespaceString::kConfigReshardingOperationsNamespace,
            [](const ReshardingCoordinatorDocument& doc) { return doc.getState(); }));
        _registry = repl::PrimaryOnlyServiceRegistry::get(getServiceContext());

        _externalState = std::make_shared<ExternalStateForTest>(getExternalStateOptions());
        auto service = makeService(getServiceContext(), _externalState);
        auto serviceName = service->getServiceName();
        _registry->registerService(std::move(service));
        _service = _registry->lookupServiceByName(serviceName);

        _registry->onStartup(opCtx);
        auto term = replicationCoordinator()->getMyLastAppliedOpTime().getTerm();
        _registry->onStepUpComplete(opCtx, term);
    }

    void tearDown() override {
        globalFailPointRegistry().disableAllFailpoints();
        externalState()->unblockGetDocumentsToCopy();
        externalState()->unblockGetDocumentsDelta();
        // Coordinators must be stepped down before their executors are shut down, and joined
        // before ConfigServerTestFixture::tearDown() clears the sharding state they use.
        _registry->onStepDown();
        TransactionCoordinatorService::get(operationContext())->interruptForStepDown();
        WaitForMajorityService::get(getServiceContext()).shutDown();
        shutdownExecutorPool();
        _registry->onShutdown();
        ConfigServerTestFixture::tearDown();
    }

    CoordinatorStateTransitionController* controller() {
        return _controller.get();
    }

    ExternalStateForTest* externalState() {
        return _externalState.get();
    }

    OsiCheckingAsyncRPCRunner* rpcRunner() {
        return dynamic_cast<OsiCheckingAsyncRPCRunner*>(
            async_rpc::detail::AsyncRPCRunner::get(getServiceContext()));
    }

    std::shared_ptr<ReshardingCoordinator> getCoordinator(
        OperationContext* opCtx, repl::PrimaryOnlyService::InstanceID instanceId) {
        auto coordinator = getCoordinatorIfExists(opCtx, instanceId);
        ASSERT_TRUE(bool(coordinator));
        return coordinator;
    }

    std::shared_ptr<ReshardingCoordinator> getCoordinatorIfExists(
        OperationContext* opCtx, repl::PrimaryOnlyService::InstanceID instanceId) {
        auto [coordinatorOpt, _] = ReshardingCoordinator::lookup(opCtx, _service, instanceId);
        return coordinatorOpt ? *coordinatorOpt : nullptr;
    }

    BSONObj getCoordinatorDocBSON(OperationContext* opCtx) {
        DBDirectClient client(opCtx);
        return client.findOne(NamespaceString::kConfigReshardingOperationsNamespace, BSONObj{});
    }

    ReshardingCoordinatorDocument getCoordinatorDoc(OperationContext* opCtx) {
        DBDirectClient client(opCtx);
        auto doc = client.findOne(NamespaceString::kConfigReshardingOperationsNamespace, BSONObj{});
        IDLParserContext errCtx("reshardingCoordFromTest");
        return ReshardingCoordinatorDocument::parse(doc, errCtx);
    }

    void checkCoordinatorDocumentRemoved(OperationContext* opCtx) {
        const auto coordinatorColl = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest{NamespaceString::kConfigReshardingOperationsNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx),
                                         AcquisitionPrerequisites::kRead},
            MODE_IS);
        ASSERT_TRUE(coordinatorColl.exists());
        ASSERT_TRUE(bool(coordinatorColl.getCollectionPtr()->isEmpty(opCtx)));
    }

    CollectionType getCollectionCatalogEntry(OperationContext* opCtx) {
        DBDirectClient client(opCtx);
        auto doc = client.findOne(NamespaceString::kConfigsvrCollectionsNamespace,
                                  BSON(CollectionType::kNssFieldName << _originalNss.ns_forTest()));
        return CollectionType{std::move(doc)};
    }

    CollectionType getTemporaryCollectionCatalogEntry(
        OperationContext* opCtx, const ReshardingCoordinatorDocument& coordinatorDoc) {
        DBDirectClient client(opCtx);
        auto doc = client.findOne(NamespaceString::kConfigsvrCollectionsNamespace,
                                  BSON(CollectionType::kNssFieldName
                                       << coordinatorDoc.getTempReshardingNss().ns_forTest()));
        return CollectionType{std::move(doc)};
    }

    void updateCoordinatorDoc(OperationContext* opCtx,
                              const UUID& reshardingUUID,
                              const BSONObj& updates) {
        DBDirectClient client(opCtx);
        const BSONObj query(
            BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName << reshardingUUID));
        client.update(NamespaceString::kConfigReshardingOperationsNamespace, query, updates);
    }

    void waitUntilCommittedCoordinatorDocReach(OperationContext* opCtx,
                                               CoordinatorStateEnum state) {
        while (true) {
            auto coordinatorDoc = getCoordinatorDocBSON(opCtx);
            auto currentState = coordinatorDoc.getStringField("state");
            if (currentState == idl::serialize(state)) {
                break;
            }
            sleepmillis(50);
        }
    }

    void makeDonorsReadyToDonateWithAssert(OperationContext* opCtx) {
        auto coordDoc = getCoordinatorDoc(opCtx);
        ASSERT_NE(coordDoc.getStartTime(), Date_t::min());

        auto donorShards = coordDoc.getDonorShards();
        auto keyPre = [](std::string_view suffix) {
            return fmt::format("{}.$[].mutableState.{}",
                               ReshardingCoordinatorDocument::kDonorShardsFieldName,
                               suffix);
        };

        BSONObjBuilder updates;
        {
            BSONObjBuilder{updates.subobjStart("$set")}
                .append(keyPre("state"), idl::serialize(DonorStateEnum::kDonatingInitialData))
                .append(keyPre("minFetchTimestamp"), _cloneTimestamp)
                .append(keyPre("bytesToClone"),
                        static_cast<long long>(totalApproxBytesToClone / donorShards.size()))
                .append(keyPre("documentsToClone"),
                        static_cast<long long>(totalApproxDocumentsToClone / donorShards.size()));
        }
        updateCoordinatorDoc(opCtx, coordDoc.getReshardingUUID(), updates.obj());
    }

    void makeRecipientsFinishedCloningWithAssert(OperationContext* opCtx) {
        auto coordDoc = getCoordinatorDoc(opCtx);
        ASSERT_NE(coordDoc.getMetrics()->getDocumentCopy()->getStart(), Date_t::min());

        auto recipientShards = coordDoc.getRecipientShards();
        // Set numDocumentsCloned to mirror what the recipient sets in _transitionToApplying.
        BSONObj updates = BSON(
            "$set" << BSON(
                std::string(ReshardingCoordinatorDocument::kRecipientShardsFieldName) +
                    ".$[].mutableState.state"
                << idl::serialize(RecipientStateEnum::kApplying)
                << std::string(ReshardingCoordinatorDocument::kRecipientShardsFieldName) +
                    ".$[].mutableState.numDocumentsCloned"
                << static_cast<long long>(totalApproxDocumentsToClone / recipientShards.size())));
        updateCoordinatorDoc(opCtx, coordDoc.getReshardingUUID(), updates);
    }

    void makeRecipientsBeInStrictConsistencyWithAssert(OperationContext* opCtx) {
        auto coordDoc = getCoordinatorDoc(opCtx);
        ASSERT_LTE(coordDoc.getMetrics()->getOplogApplication()->getStart(),
                   coordDoc.getMetrics()->getOplogApplication()->getStop());

        auto recipientShards = coordDoc.getRecipientShards();
        BSONObj updates = BSON(
            "$set" << BSON(
                std::string(ReshardingCoordinatorDocument::kRecipientShardsFieldName) +
                    ".$[].mutableState.state"
                << idl::serialize(RecipientStateEnum::kStrictConsistency)
                << std::string(ReshardingCoordinatorDocument::kRecipientShardsFieldName) +
                    ".$[].mutableState.totalNumDocuments"
                << static_cast<long long>(totalApproxDocumentsToClone / recipientShards.size())));
        updateCoordinatorDoc(opCtx, coordDoc.getReshardingUUID(), updates);
    }

    void makeDonorsProceedToDone(OperationContext* opCtx, UUID reshardingUUID) {
        BSONObj updates =
            BSON("$set" << BSON(std::string(ReshardingCoordinatorDocument::kDonorShardsFieldName) +
                                    ".$[].mutableState.state"
                                << idl::serialize(DonorStateEnum::kDone)));
        updateCoordinatorDoc(opCtx, reshardingUUID, updates);
    }

    void makeDonorsProceedToDone(OperationContext* opCtx) {
        makeDonorsProceedToDone(opCtx, getCoordinatorDoc(opCtx).getReshardingUUID());
    }

    void makeDonorsProceedToDoneWithAssert(OperationContext* opCtx) {
        auto coordDoc = getCoordinatorDoc(opCtx);
        ASSERT_LTE(coordDoc.getMetrics()->getDocumentCopy()->getStart(),
                   coordDoc.getMetrics()->getDocumentCopy()->getStop());
        makeDonorsProceedToDone(opCtx, coordDoc.getReshardingUUID());
    }

    void makeRecipientsProceedToDone(OperationContext* opCtx, UUID reshardingUUID) {
        BSONObj updates = BSON(
            "$set" << BSON(std::string(ReshardingCoordinatorDocument::kRecipientShardsFieldName) +
                               ".$[].mutableState.state"
                           << idl::serialize(RecipientStateEnum::kDone)));
        updateCoordinatorDoc(opCtx, reshardingUUID, updates);
    }

    void makeRecipientsProceedToDone(OperationContext* opCtx) {
        makeRecipientsProceedToDone(opCtx, getCoordinatorDoc(opCtx).getReshardingUUID());
    }

    void makeRecipientsProceedToDoneWithAssert(OperationContext* opCtx) {
        auto coordDoc = getCoordinatorDoc(opCtx);
        ASSERT_LTE(coordDoc.getMetrics()->getDocumentCopy()->getStart(),
                   coordDoc.getMetrics()->getDocumentCopy()->getStop());
        makeRecipientsProceedToDone(opCtx, coordDoc.getReshardingUUID());
    }

    void makeRecipientsReturnErrorWithAssert(OperationContext* opCtx) {
        auto coordDoc = getCoordinatorDoc(opCtx);
        ASSERT_NE(coordDoc.getMetrics()->getDocumentCopy()->getStart(), Date_t::min());

        Status abortReasonStatus{ErrorCodes::SnapshotUnavailable, "test simulated error"};
        BSONObjBuilder tmpBuilder;
        abortReasonStatus.serialize(&tmpBuilder);

        BSONObj updates =
            BSON("$set" << BSON(
                     std::string(ReshardingCoordinatorDocument::kRecipientShardsFieldName) +
                         ".$[].mutableState.state"
                     << idl::serialize(RecipientStateEnum::kError)
                     << std::string(ReshardingCoordinatorDocument::kRecipientShardsFieldName) +
                         ".$[].mutableState.abortReason"
                     << tmpBuilder.obj()));
        updateCoordinatorDoc(opCtx, coordDoc.getReshardingUUID(), updates);
    }

    void stepUp(OperationContext* opCtx) {
        auto replCoord = repl::ReplicationCoordinator::get(getServiceContext());
        auto currOpTime = replCoord->getMyLastAppliedOpTime();
        ++_term;
        auto newOpTime = repl::OpTime{currOpTime.getTimestamp(), _term};

        ASSERT_OK(replCoord->setFollowerMode(repl::MemberState::RS_PRIMARY));
        ASSERT_OK(replCoord->updateTerm(opCtx, _term));
        replCoord->setMyLastAppliedOpTimeAndWallTimeForward({newOpTime, {}});
        _registry->onStepUpComplete(opCtx, _term);
    }

    void stepDown(OperationContext* opCtx) {
        ASSERT_OK(repl::ReplicationCoordinator::get(getServiceContext())
                      ->setFollowerMode(repl::MemberState::RS_SECONDARY));
        _registry->onStepDown();

        auto serviceCtx = opCtx->getServiceContext();
        for (ServiceContext::LockedClientsCursor cursor(serviceCtx);
             Client* client = cursor.next();) {
            if (!client->canKillOperationInStepdown()) {
                continue;
            }
            ClientLock lk(client);
            OperationContext* toKill = client->getOperationContext();
            if (toKill && !toKill->isKillPending() && toKill->getOpID() != opCtx->getOpID()) {
                auto locker = shard_role_details::getLocker(toKill);
                if (toKill->shouldAlwaysInterruptAtStepDownOrUp() ||
                    locker->wasGlobalLockTakenInModeConflictingWithWrites()) {
                    serviceCtx->killOperation(lk, toKill);
                }
            }
        }
    }

protected:
    repl::PrimaryOnlyService* _service = nullptr;

    std::shared_ptr<CoordinatorStateTransitionController> _controller;
    std::shared_ptr<ExternalStateForTest> _externalState;

    OpObserverRegistry* _opObserverRegistry = nullptr;

    repl::PrimaryOnlyServiceRegistry* _registry = nullptr;

    NamespaceString _originalNss = NamespaceString::createNamespaceString_forTest("db.foo");
    UUID _originalUUID = UUID::gen();
    OID _originalEpoch = OID::gen();
    Timestamp _originalTimestamp = Timestamp(1);

    NamespaceString _tempNss = NamespaceString::createNamespaceString_forTest(
        "db.system.resharding." + _originalUUID.toString());
    UUID _reshardingUUID = UUID::gen();
    OID _tempEpoch = OID::gen();
    Timestamp _tempTimestamp = Timestamp(2);
    ShardKeyPattern _oldShardKey = ShardKeyPattern(BSON("oldShardKey" << 1));
    ShardKeyPattern _newShardKey = ShardKeyPattern(BSON("newShardKey" << 1));

    Timestamp _cloneTimestamp = Timestamp(Date_t::now());

    unittest::ServerParameterGuard _serverParamController{
        "reshardingMinimumOperationDurationMillis", 0};

    long long _term = 0;

    static constexpr long totalApproxBytesToClone = 10000;
    static constexpr long totalApproxDocumentsToClone = 100;
};

}  // namespace resharding_coordinator_test
}  // namespace mongo
