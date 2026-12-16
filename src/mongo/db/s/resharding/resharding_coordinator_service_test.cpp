// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/s/resharding/resharding_coordinator_service.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/commands/feature_compatibility_version.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/global_catalog/shard_key_pattern.h"
#include "mongo/db/global_catalog/type_collection.h"
#include "mongo/db/global_catalog/type_database_gen.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/s/resharding/resharding_coordinator.h"
#include "mongo/db/s/resharding/resharding_coordinator_observer.h"
#include "mongo/db/s/resharding/resharding_coordinator_service_test_fixture.h"
#include "mongo/db/s/resharding/resharding_cumulative_metrics.h"
#include "mongo/db/s/resharding/resharding_runtime_server_parameters_gen.h"
#include "mongo/db/s/resharding/resharding_service_test_helpers.h"
#include "mongo/db/s/resharding/resharding_util.h"
#include "mongo/db/versioning_protocol/database_version.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/s/resharding/resharding_coordinator_service_conflicting_op_in_progress_info.h"
#include "mongo/s/resharding/type_collection_fields_gen.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/log_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/concurrency/thread_pool.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"

#include <functional>
#include <string>
#include <string_view>

#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo {
namespace {

constexpr Milliseconds kOneDayMillis{24 * 3600 * 1000};

using CoordinatorStateTransitionController =
    resharding_service_test_helpers::StateTransitionController<CoordinatorStateEnum>;
using OpObserverForTest = resharding_service_test_helpers::
    StateTransitionControllerOpObserver<CoordinatorStateEnum, ReshardingCoordinatorDocument>;
using PauseDuringStateTransitions =
    resharding_service_test_helpers::PauseDuringStateTransitions<CoordinatorStateEnum>;

using resharding_coordinator_test::ExternalStateForTest;
using resharding_coordinator_test::ReshardingCoordinatorServiceForTest;
using resharding_coordinator_test::ReshardingCoordinatorServiceTestCommon;

class ReshardingCoordinatorServiceTestBase : public ReshardingCoordinatorServiceTestCommon {
public:
    struct ReshardingOptions {
        const std::vector<ShardId> donorShardIds;
        const std::vector<ShardId> recipientShardIds;
        const std::set<ShardId> recipientShardIdsNoInitialChunks;
        bool performVerification;
        boost::optional<UUID> userReshardingUUID;

        ReshardingOptions(std::vector<ShardId> donorShardIds_,
                          std::vector<ShardId> recipientShardIds_,
                          std::set<ShardId> recipientShardIdsNoInitialChunks_ = {},
                          bool performVerification_ = true)
            : donorShardIds(donorShardIds_),
              recipientShardIds(recipientShardIds_),
              recipientShardIdsNoInitialChunks(recipientShardIdsNoInitialChunks_),
              performVerification(performVerification_) {
            ASSERT_GT(donorShardIds.size(), 0);
            ASSERT_GT(recipientShardIds.size(), 0);
            ASSERT_GT(recipientShardIds.size(), recipientShardIdsNoInitialChunks.size());
        };
    };

    ReshardingOptions makeDefaultReshardingOptions() {
        // Make the resharding operation have all shards as the donors and recipients.
        auto donorShardIds = getShardIds();
        auto recipientShardIds = getShardIds();
        return {donorShardIds, recipientShardIds};
    }

    ExternalStateForTest::Options getExternalStateOptions() const override = 0;

    ReshardingCoordinatorDocument makeCoordinatorDoc(CoordinatorStateEnum state,
                                                     UUID reshardingUUID,
                                                     NamespaceString originalNss,
                                                     NamespaceString tempNss,
                                                     const ShardKeyPattern& newShardKey,
                                                     const ReshardingOptions& reshardingOptions) {
        CommonReshardingMetadata meta(
            reshardingUUID, originalNss, _originalUUID, tempNss, newShardKey.toBSON());
        meta.setPerformVerification(reshardingOptions.performVerification);
        meta.setStartTime(getServiceContext()->getFastClockSource()->now());

        const auto fcvSnapshot = serverGlobalParams.featureCompatibility.acquireFCVSnapshot();
        // (Generic FCV reference): A transitional FCV is not a valid value for the startingFCV
        // field, and resharding is never allowed to start during an FCV transition anyway.
        if (!fcvSnapshot.isUpgradingOrDowngrading()) {
            meta.setStartingFCV(fcvSnapshot.getVersion());
        }

        ForwardableOperationMetadata fom;
        fom.setVersionContext(VersionContext{fcvSnapshot});
        meta.setForwardableOpMetadata(std::move(fom));

        // Participants are created when entering preparing-to-donate, and the clone timestamp when
        // entering cloning, matching production.
        std::vector<DonorShardEntry> donorShards;
        std::vector<RecipientShardEntry> recipientShards;
        if (state >= CoordinatorStateEnum::kPreparingToDonate) {
            std::transform(reshardingOptions.donorShardIds.begin(),
                           reshardingOptions.donorShardIds.end(),
                           std::back_inserter(donorShards),
                           [](auto shardId) { return DonorShardEntry{shardId, {}}; });

            std::transform(reshardingOptions.recipientShardIds.begin(),
                           reshardingOptions.recipientShardIds.end(),
                           std::back_inserter(recipientShards),
                           [](auto shardId) { return RecipientShardEntry{shardId, {}}; });
        }

        ReshardingCoordinatorDocument doc(state, donorShards, recipientShards);
        doc.setCommonReshardingMetadata(meta);
        doc.setSourceKey(_oldShardKey.toBSON());
        if (state >= CoordinatorStateEnum::kCloning) {
            resharding::emplaceCloneTimestampIfExists(doc, _cloneTimestamp);
        }
        doc.setUserReshardingUUID(reshardingOptions.userReshardingUUID);

        // Set demo mode to true for testing purposes to avoid the delay before commit monitor
        // queries recipient.
        doc.setDemoMode(true);

        return doc;
    }


    CollectionType makeOriginalCollectionCatalogEntry(
        ReshardingCoordinatorDocument coordinatorDoc,
        boost::optional<TypeCollectionReshardingFields> reshardingFields,
        OID epoch,
        Date_t lastUpdated) {
        UUID uuid = UUID::gen();
        BSONObj shardKey;
        if (coordinatorDoc.getState() >= CoordinatorStateEnum::kCommitting) {
            uuid = _reshardingUUID;
            shardKey = _newShardKey.toBSON();
        } else {
            uuid = _originalUUID;
            shardKey = _oldShardKey.toBSON();
        }

        CollectionType collType(coordinatorDoc.getSourceNss(),
                                std::move(epoch),
                                Timestamp(1, 2),
                                lastUpdated,
                                std::move(uuid),
                                shardKey);
        if (reshardingFields)
            collType.setReshardingFields(std::move(reshardingFields.value()));

        if (coordinatorDoc.getState() >= CoordinatorStateEnum::kPreparingToDonate) {
            collType.setAllowChunkOperations(false);
        }
        return collType;
    }

    ReshardingCoordinatorDocument insertStateAndCatalogEntries(
        CoordinatorStateEnum state, OID epoch, const ReshardingOptions& reshardingOptions) {
        return insertStateAndCatalogEntries(
            state, epoch, _reshardingUUID, _originalNss, _tempNss, _newShardKey, reshardingOptions);
    }

    ReshardingCoordinatorDocument insertStateAndCatalogEntries(
        CoordinatorStateEnum state,
        OID epoch,
        UUID reshardingUUID,
        NamespaceString originalNss,
        NamespaceString tempNss,
        const ShardKeyPattern& newShardKey,
        const ReshardingOptions& reshardingOptions) {
        auto opCtx = operationContext();
        DBDirectClient client(opCtx);

        // Keep the synthesized participants in sync with the options this coordinator is built
        // from, so custom shard lists are not silently replaced.
        externalState()->setParticipants(
            reshardingUUID, reshardingOptions.donorShardIds, reshardingOptions.recipientShardIds);

        auto coordinatorDoc = makeCoordinatorDoc(
            state, reshardingUUID, originalNss, tempNss, newShardKey, reshardingOptions);

        TypeCollectionReshardingFields reshardingFields(coordinatorDoc.getReshardingUUID());
        reshardingFields.setState(coordinatorDoc.getState());
        reshardingFields.setDonorFields(
            TypeCollectionDonorFields(coordinatorDoc.getTempReshardingNss(),
                                      coordinatorDoc.getReshardingKey(),
                                      resharding::extractShardIdsFromParticipantEntries(
                                          coordinatorDoc.getRecipientShards())));

        auto originalNssCatalogEntry = makeOriginalCollectionCatalogEntry(
            coordinatorDoc,
            reshardingFields,
            std::move(epoch),
            opCtx->getServiceContext()->getPreciseClockSource()->now());
        client.insert(NamespaceString::kConfigsvrCollectionsNamespace,
                      originalNssCatalogEntry.toBSON());

        const auto primaryShardId = coordinatorDoc.getDonorShards().empty()
            ? reshardingOptions.donorShardIds.front()
            : coordinatorDoc.getDonorShards().front().getId();
        DatabaseType dbDoc(coordinatorDoc.getSourceNss().dbName(),
                           primaryShardId,
                           DatabaseVersion{UUID::gen(), Timestamp(1, 1)});
        client.insert(NamespaceString::kConfigDatabasesNamespace, dbDoc.toBSON());

        return coordinatorDoc;
    }

    void insertChunkAndZoneEntries(std::vector<ChunkType> chunks, std::vector<TagsType> zones) {
        auto opCtx = operationContext();
        DBDirectClient client(opCtx);

        for (const auto& chunk : chunks) {
            client.insert(NamespaceString::kConfigsvrChunksNamespace, chunk.toConfigBSON());
        }

        for (const auto& zone : zones) {
            client.insert(TagsType::ConfigNS, zone.toBSON());
        }
    }

    std::vector<ChunkType> makeChunks(const UUID& uuid,
                                      OID epoch,
                                      const Timestamp& timestamp,
                                      const ShardKeyPattern& shardKey,
                                      const std::vector<ShardId>& shardIds) {
        auto chunkRanges =
            _newShardKey.isShardKey(shardKey.toBSON()) ? _newChunkRanges : _oldChunkRanges;
        ASSERT_GTE(chunkRanges.size(), shardIds.size());

        int currentIndex = 0;
        auto getNextShardId = [&] {
            return shardIds[currentIndex++ % shardIds.size()];
        };

        // Use round-robin to distribute chunks among the given shards.
        ChunkVersion version({epoch, timestamp}, {1, 0});
        ChunkType chunk1(uuid, chunkRanges[0], version, getNextShardId());
        chunk1.setName(OID::gen());
        version.incMinor();
        ChunkType chunk2(uuid, chunkRanges[1], version, getNextShardId());
        chunk2.setName(OID::gen());

        return std::vector<ChunkType>{chunk1, chunk2};
    }

    void makeAndInsertChunksForDonorShard(const UUID& uuid,
                                          OID epoch,
                                          const Timestamp& timestamp,
                                          const ShardKeyPattern& shardKey,
                                          const std::vector<ShardId> shardIds) {
        auto chunks = makeChunks(uuid, epoch, timestamp, shardKey, shardIds);
        insertChunkAndZoneEntries(std::move(chunks), {});
    }

    void killAllReshardingCoordinatorOps() {
        for (ServiceContext::LockedClientsCursor cursor(getServiceContext());
             Client* client = cursor.next();) {
            invariant(client);

            ClientLock lk(client);
            if (auto opCtx = client->getOperationContext()) {
                std::string_view desc(client->desc());

                // Resharding coordinator doc changes are run under WithTransaction, which uses
                // AlternativeSessionRegion.
                if (desc.find("alternative-session-region") != std::string::npos) {
                    getServiceContext()->killOperation(lk, opCtx);
                }
            }
        }
    }

    auto initializeAndGetCoordinator() {
        return initializeAndGetCoordinator(
            _reshardingUUID, _originalNss, _tempNss, _newShardKey, _originalUUID, _oldShardKey);
    }

    std::shared_ptr<ReshardingCoordinator> initializeAndGetCoordinator(
        UUID reshardingUUID,
        NamespaceString originalNss,
        NamespaceString tempNss,
        const ShardKeyPattern& newShardKey,
        UUID originalUUID,
        const ShardKeyPattern& oldShardKey,
        boost::optional<ReshardingOptions> reshardingOptions = boost::none) {
        if (!reshardingOptions) {
            reshardingOptions.emplace(makeDefaultReshardingOptions());
        }

        auto doc = insertStateAndCatalogEntries(CoordinatorStateEnum::kUnused,
                                                _originalEpoch,
                                                reshardingUUID,
                                                originalNss,
                                                tempNss,
                                                newShardKey,
                                                *reshardingOptions);
        auto opCtx = operationContext();

        makeAndInsertChunksForDonorShard(originalUUID,
                                         _originalEpoch,
                                         _originalTimestamp,
                                         oldShardKey,
                                         reshardingOptions->donorShardIds);

        std::vector<ShardId> recipientShardIdsForInitialChunks;
        std::copy_if(reshardingOptions->recipientShardIds.begin(),
                     reshardingOptions->recipientShardIds.end(),
                     std::back_inserter(recipientShardIdsForInitialChunks),
                     [&](auto shardId) {
                         return !reshardingOptions->recipientShardIdsNoInitialChunks.contains(
                             shardId);
                     });

        auto initialChunks = makeChunks(reshardingUUID,
                                        _tempEpoch,
                                        _tempTimestamp,
                                        newShardKey,
                                        recipientShardIdsForInitialChunks);

        std::vector<ReshardedChunk> presetReshardedChunks;
        for (const auto& chunk : initialChunks) {
            presetReshardedChunks.emplace_back(chunk.getShard(), chunk.getMin(), chunk.getMax());
        }

        doc.setPresetReshardedChunks(presetReshardedChunks);

        return ReshardingCoordinator::getOrCreate(
            opCtx, _service, doc.toBSON(), FixedFCVRegion{opCtx});
    }

    using TransitionFunctionMap = stdx::unordered_map<CoordinatorStateEnum, std::function<void()>>;

    static std::vector<CoordinatorStateEnum> defaultReshardingCompletionStates() {
        return {CoordinatorStateEnum::kPreparingToDonate,
                CoordinatorStateEnum::kCloning,
                CoordinatorStateEnum::kApplying,
                CoordinatorStateEnum::kBlockingWrites,
                CoordinatorStateEnum::kCommitting};
    }

    size_t countInstanceExecutorThreads() {
        size_t count = 0;
        for (ServiceContext::LockedClientsCursor cursor(getServiceContext());
             Client* client = cursor.next();) {
            if (std::string_view(client->desc())
                    .starts_with("ReshardingCoordinatorServiceInstance-")) {
                ++count;
            }
        }
        return count;
    }

    void waitUntilNoInstanceExecutorThreads() {
        // Pick a deadline for teardown well under the idle expiration timeout.
        const auto deadline = Date_t::now() + ThreadPool::Options{}.maxIdleThreadAge / 2;
        while (countInstanceExecutorThreads() != 0) {
            ASSERT_LT(Date_t::now(), deadline);
            sleepmillis(50);
        }
    }

    /**
     * Starts a coordinator and fails the config.tags count, the last read of the cloning post
     * check, with `errorCode`.
     */
    std::shared_ptr<ReshardingCoordinator> startAndFailCloningPostCheckCatalogRead(
        OperationContext* opCtx, ErrorCodes::Error errorCode) {
        // Hold the coordinator past the preparing-to-donate post check so only cloning's fails.
        boost::optional<FailPointEnableBlock> pauseAfterPreparingToDonate;
        pauseAfterPreparingToDonate.emplace("reshardingPauseCoordinatorAfterPreparingToDonate");
        auto coordinator = initializeAndGetCoordinator();
        pauseAfterPreparingToDonate->wait(opCtx, 1);

        FailPointEnableBlock failCount(
            "failCommand",
            FailPoint::ModeOptions{
                .mode = FailPoint::nTimes,
                .val = 1,
                .extra = BSON("errorCode"
                              << errorCode << "failCommands" << BSON_ARRAY("count") << "namespace"
                              << NamespaceString::kConfigsvrTagsNamespace.ns_forTest()
                              << "failLocalClients" << true << "failInternalCommands" << true)});
        pauseAfterPreparingToDonate.reset();
        makeDonorsReadyToDonateWithAssert(opCtx);
        failCount.wait(opCtx, 1);
        return coordinator;
    }

    void runFromCloningToCompletion(OperationContext* opCtx,
                                    const std::shared_ptr<ReshardingCoordinator>& coordinator) {
        waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);
        makeRecipientsFinishedCloningWithAssert(opCtx);

        waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);
        coordinator->onOkayToEnterCritical();

        waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kBlockingWrites);
        makeRecipientsBeInStrictConsistencyWithAssert(opCtx);

        waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCommitting);
        makeDonorsProceedToDoneWithAssert(opCtx);
        makeRecipientsProceedToDoneWithAssert(opCtx);

        ASSERT_OK(coordinator->getCompletionFuture().getNoThrow());
    }

    void runReshardingToCompletion() {
        runReshardingToCompletion(TransitionFunctionMap{});
    }

    void runReshardingToCompletion(
        const TransitionFunctionMap& transitionFunctions,
        std::unique_ptr<PauseDuringStateTransitions> stateTransitionsGuard = nullptr,
        std::vector<CoordinatorStateEnum> states = defaultReshardingCompletionStates(),
        boost::optional<ReshardingOptions> reshardingOptions = boost::none,
        boost::optional<CoordinatorStateEnum> errorState = boost::none,
        boost::optional<CoordinatorStateEnum> failoverAtState = boost::none) {
        auto runFunctionForState = [&](CoordinatorStateEnum state) {
            auto it = transitionFunctions.find(state);
            if (it == transitionFunctions.end()) {
                return;
            }
            it->second();
        };

        if (!stateTransitionsGuard) {
            stateTransitionsGuard =
                std::make_unique<PauseDuringStateTransitions>(controller(), states);
        }

        auto opCtx = operationContext();
        auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                       _originalNss,
                                                       _tempNss,
                                                       _newShardKey,
                                                       _originalUUID,
                                                       _oldShardKey,
                                                       reshardingOptions);

        for (const auto state : states) {
            stateTransitionsGuard->wait(state);
            ASSERT_FALSE(getCollectionCatalogEntry(opCtx).getAllowChunkOperations());
            runFunctionForState(state);
            stateTransitionsGuard->unset(state);

            if (errorState && state == *errorState) {
                // The abort path skips the observer wait and races kAborting -> kDone, so polling
                // for kAborting and advancing participants would either spin or fail.
                ASSERT_EQ(coordinator->getCompletionFuture().getNoThrow(),
                          ErrorCodes::InternalError);
                checkCoordinatorDocumentRemoved(opCtx);
                return;
            } else {
                waitUntilCommittedCoordinatorDocReach(opCtx, state);
                if (failoverAtState && state == *failoverAtState) {
                    stepDown(opCtx);
                    ASSERT_EQ(coordinator->getCompletionFuture().getNoThrow(),
                              ErrorCodes::CallbackCanceled);
                    coordinator.reset();

                    stepUp(opCtx);
                    auto instanceId = BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName
                                           << _reshardingUUID);
                    coordinator = getCoordinator(opCtx, instanceId);
                }
            }

            switch (state) {
                case CoordinatorStateEnum::kPreparingToDonate:
                    makeDonorsReadyToDonateWithAssert(opCtx);
                    break;
                case CoordinatorStateEnum::kCloning:
                    makeRecipientsFinishedCloningWithAssert(opCtx);
                    break;
                case CoordinatorStateEnum::kApplying:
                    coordinator->onOkayToEnterCritical();
                    break;
                case CoordinatorStateEnum::kBlockingWrites:
                    makeRecipientsBeInStrictConsistencyWithAssert(opCtx);
                    break;
                case CoordinatorStateEnum::kCommitting:
                    makeDonorsProceedToDoneWithAssert(opCtx);
                    makeRecipientsProceedToDoneWithAssert(opCtx);
                    break;
                default:
                    break;
            }
        }
        coordinator->getCompletionFuture().get(opCtx);
        ASSERT_TRUE(getCollectionCatalogEntry(opCtx).getAllowChunkOperations());

        BSONObjBuilder bob;
        ReshardingCumulativeMetrics::getForResharding(operationContext()->getServiceContext())
            ->reportForServerStatus(&bob);
        auto cumulativeMetricsBSON = bob.obj();
        ASSERT_EQ(cumulativeMetricsBSON["resharding"]["countStarted"].numberInt(), 1);
        ASSERT_EQ(cumulativeMetricsBSON["resharding"]["countSucceeded"].numberInt(), 1);
    }

    /**
     * Same as runReshardingToCompletion(), but performs a `stepDown`/`stepUp`
     * immediately after `failoverAtState` is reached.
     */
    void runReshardingToCompletionWithFailoverAt(CoordinatorStateEnum failoverAtState) {
        runReshardingToCompletion(TransitionFunctionMap{},
                                  /*stateTransitionsGuard=*/nullptr,
                                  defaultReshardingCompletionStates(),
                                  /*reshardingOptions=*/boost::none,
                                  /*errorState=*/boost::none,
                                  failoverAtState);
    }

    int64_t getDocumentsToCopyForDonor(const ShardId& shardId) {
        auto it = documentsToCopy.find(shardId);
        ASSERT(it != documentsToCopy.end());
        return it->second;
    }

    int64_t getDocumentsDeltaForDonor(const ShardId& shardId) {
        auto it = documentsDelta.find(shardId);
        ASSERT(it != documentsDelta.end());
        return it->second;
    }

    void checkDonorDocumentsToCopyMetrics(const ReshardingCoordinatorDocument& coordinatorDoc) {
        if (coordinatorDoc.getState() < CoordinatorStateEnum::kApplying) {
            return;
        }
        for (const auto& donorShard : coordinatorDoc.getDonorShards()) {
            if (coordinatorDoc.getCommonReshardingMetadata().getPerformVerification()) {
                ASSERT_EQUALS(*donorShard.getDocumentsToCopy(),
                              getDocumentsToCopyForDonor(donorShard.getId()));
            } else {
                ASSERT_FALSE(donorShard.getDocumentsToCopy().has_value());
            }
        }
    }

    void checkDonorDocumentsFinalMetrics(const ReshardingCoordinatorDocument& coordinatorDoc) {
        // Final metrics don't get written until after recipients transition to strict consistency.
        if (coordinatorDoc.getState() <= CoordinatorStateEnum::kBlockingWrites) {
            return;
        }
        if (!coordinatorDoc.getCommonReshardingMetadata().getPerformVerification()) {
            for (const auto& donorShardEntry : coordinatorDoc.getDonorShards()) {
                ASSERT_FALSE(donorShardEntry.getDocumentsFinal().has_value());
            }
            return;
        }
        // documentsFinal is persisted by the delta collector in a separate write within the
        // kBlockingWrites phase, after the state transition write itself, so re-read until it
        // lands.
        auto doc = coordinatorDoc;
        const auto deadline = Date_t::now() + Minutes{1};
        while (!doc.getDonorShards().front().getDocumentsFinal()) {
            ASSERT_LT(Date_t::now(), deadline)
                << "timed out waiting for donor documentsFinal to be persisted";
            sleepmillis(50);
            doc = getCoordinatorDoc(operationContext());
        }
        for (const auto& donorShardEntry : doc.getDonorShards()) {
            ASSERT_EQUALS(donorShardEntry.getDocumentsFinal(),
                          *donorShardEntry.getDocumentsToCopy() +
                              getDocumentsDeltaForDonor(donorShardEntry.getId()));
        }
    }

    void runReshardingToCompletionAssertApproxToCopyMetrics(
        const ReshardingOptions& reshardingOptions) {
        long numRecipientsToClone = reshardingOptions.recipientShardIds.size() -
            reshardingOptions.recipientShardIdsNoInitialChunks.size();
        long expectedApproxBytesToClone = totalApproxBytesToClone / numRecipientsToClone;
        long expectedApproxDocumentsToClone = totalApproxDocumentsToClone / numRecipientsToClone;

        auto checkPersistentStates = [&] {
            auto opCtx = operationContext();
            auto coordinatorDoc = getCoordinatorDoc(opCtx);
            if (coordinatorDoc.getState() >= CoordinatorStateEnum::kCloning) {
                ASSERT_EQ(*coordinatorDoc.getApproxBytesToCopy(), expectedApproxBytesToClone);
                ASSERT_EQ(*coordinatorDoc.getApproxDocumentsToCopy(),
                          expectedApproxDocumentsToClone);
            }
        };

        auto transitionFunctions =
            TransitionFunctionMap{{CoordinatorStateEnum::kCloning, checkPersistentStates},
                                  {CoordinatorStateEnum::kApplying, checkPersistentStates},
                                  {CoordinatorStateEnum::kBlockingWrites, checkPersistentStates},
                                  {CoordinatorStateEnum::kCommitting, checkPersistentStates}};
        auto states = {CoordinatorStateEnum::kPreparingToDonate,
                       CoordinatorStateEnum::kCloning,
                       CoordinatorStateEnum::kApplying,
                       CoordinatorStateEnum::kBlockingWrites,
                       CoordinatorStateEnum::kCommitting};
        runReshardingToCompletion(
            transitionFunctions, /*stateTransitionsGuard=*/nullptr, states, reshardingOptions);
    }

    void runReshardingAbortWithoutQuiescingBeforeFailover(
        CoordinatorStateEnum state, resharding::AbortType abortTypeAfterFailover) {
        // Set a large quiesce period to test that there is no quiescing both before and after
        // failover, regardless of the abort type after failover.
        unittest::ServerParameterGuard quiescePeriodMillis{
            "reshardingCoordinatorQuiescePeriodMillis", kOneDayMillis.count()};

        // Set the failpoint to pause the coordinator before it removes the state doc. Otherwise,
        // the doc would get removed as soon as the resharding operation aborts since there is
        // no quiescing.
        auto pauseCoordinatorBeforeRemovingStateDoc =
            globalFailPointRegistry().find("reshardingPauseCoordinatorBeforeRemovingStateDoc");
        pauseCoordinatorBeforeRemovingStateDoc->setMode(FailPoint::alwaysOn);

        auto opCtx = operationContext();
        auto coordinator = initializeAndGetCoordinator();

        if (state >= CoordinatorStateEnum::kPreparingToDonate) {
            waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
        }

        if (state >= CoordinatorStateEnum::kCloning) {
            makeDonorsReadyToDonateWithAssert(opCtx);
            waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);
        }

        if (state >= CoordinatorStateEnum::kApplying) {
            makeRecipientsFinishedCloningWithAssert(opCtx);
            waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);
        }

        if (state >= CoordinatorStateEnum::kBlockingWrites) {
            coordinator->onOkayToEnterCritical();
            waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kBlockingWrites);
        }

        // Initiate an abort with FCV change as the reason.
        auto abortReason0 = resharding::kFCVChangeAbortReason;
        coordinator->abort({abortReason0, resharding::AbortType::kAbortWithQuiesce});

        // Wait for the coordinator to transition to the "aborting" state.
        waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kAborting);

        stepDown(opCtx);
        coordinator.reset();
        // Unset the failpoint above to allow the coordinator to remove the state doc after stepup.
        pauseCoordinatorBeforeRemovingStateDoc->setMode(FailPoint::off, 0);

        // Pause the coordinator before it initializes the cancellation token holder after stepping
        // up.
        auto pauseBeforeCTHolderInitialization =
            globalFailPointRegistry().find("pauseBeforeCTHolderInitialization");
        auto timesEnteredFailPoint =
            pauseBeforeCTHolderInitialization->setMode(FailPoint::alwaysOn);

        stepUp(opCtx);
        pauseBeforeCTHolderInitialization->waitForTimesEntered(timesEnteredFailPoint + 1);

        auto instanceId =
            BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName << _reshardingUUID);
        coordinator = getCoordinator(opCtx, instanceId);

        // Try to abort again with user abort as the reason.
        auto abortReason1 = resharding::kUserAbortReason;
        coordinator->abort({abortReason1, abortTypeAfterFailover});

        // Unset the failpoint to allow the coordinator to initialize the cancellation token holder
        // and start recovering the resharding operation.
        pauseBeforeCTHolderInitialization->setMode(FailPoint::off, 0);

        // Wait for completion and verify the original abort reason is still used.
        ASSERT_EQ(coordinator->getCompletionFuture().getNoThrow(), abortReason0);

        // Verify allowChunkOperations is restored after abort completes.
        ASSERT_TRUE(getCollectionCatalogEntry(opCtx).getAllowChunkOperations());

        // There should be no quiescing regardless of the abort type after failover, i.e. the wait
        // should finish immediately.
        coordinator->getQuiescePeriodFinishedFuture().wait();
    }

    void runReshardingAbortWithQuiescingBeforeFailover(
        CoordinatorStateEnum state, resharding::AbortType abortTypeAfterFailover) {
        // Set a large quiesce period to test that there is quiescing before failover and no
        // quiescing after failover if the abort type after failover specifies skip quiescing.
        unittest::ServerParameterGuard quiescePeriodMillis{
            "reshardingCoordinatorQuiescePeriodMillis", kOneDayMillis.count()};

        auto opCtx = operationContext();

        auto reshardingOptions = makeDefaultReshardingOptions();
        // Set a user resharding UUID to enable quiescing.
        reshardingOptions.userReshardingUUID = UUID::gen();
        auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                       _originalNss,
                                                       _tempNss,
                                                       _newShardKey,
                                                       _originalUUID,
                                                       _oldShardKey,
                                                       reshardingOptions);

        if (state >= CoordinatorStateEnum::kPreparingToDonate) {
            waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
        }

        if (state >= CoordinatorStateEnum::kCloning) {
            makeDonorsReadyToDonateWithAssert(opCtx);
            waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);
        }

        if (state >= CoordinatorStateEnum::kApplying) {
            makeRecipientsFinishedCloningWithAssert(opCtx);
            waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);
        }

        if (state >= CoordinatorStateEnum::kBlockingWrites) {
            coordinator->onOkayToEnterCritical();
            waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kBlockingWrites);
        }

        // Initiate an abort with FCV change as the reason.
        auto abortReason0 = resharding::kFCVChangeAbortReason;
        coordinator->abort({abortReason0, resharding::AbortType::kAbortWithQuiesce});

        // Wait for the coordinator to transition to the "quiesced" state.
        waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kQuiesced);

        // Verify allowChunkOperations is restored after reaching kQuiesced.
        ASSERT_TRUE(getCollectionCatalogEntry(opCtx).getAllowChunkOperations());

        stepDown(opCtx);
        coordinator.reset();

        // Pause the coordinator before it initializes the cancellation token holder after stepping
        // up.
        auto pauseBeforeCTHolderInitialization =
            globalFailPointRegistry().find("pauseBeforeCTHolderInitialization");
        auto timesEnteredFailPoint =
            pauseBeforeCTHolderInitialization->setMode(FailPoint::alwaysOn);

        stepUp(opCtx);
        pauseBeforeCTHolderInitialization->waitForTimesEntered(timesEnteredFailPoint + 1);

        auto instanceId =
            BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName << _reshardingUUID);
        coordinator = getCoordinator(opCtx, instanceId);

        // Try to abort again with user abort as the reason.
        auto abortReason1 = resharding::kUserAbortReason;
        coordinator->abort({abortReason1, abortTypeAfterFailover});
        pauseBeforeCTHolderInitialization->setMode(FailPoint::off, 0);

        // Wait for completion and verify the original abort reason is still used.
        ASSERT_EQ(coordinator->getCompletionFuture().getNoThrow(), abortReason0);
        // If the abort requests after failover specifies skip quiescing, there should be
        // no quiescing.
        if (abortTypeAfterFailover == resharding::AbortType::kAbortSkipQuiesce) {
            coordinator->getQuiescePeriodFinishedFuture().wait();
        } else {
            ASSERT(!coordinator->getQuiescePeriodFinishedFuture().isReady());
        }
    }

    const std::vector<ChunkRange> _oldChunkRanges = {
        ChunkRange(_oldShardKey.getKeyPattern().globalMin(), BSON("oldShardKey" << 12345)),
        ChunkRange(BSON("oldShardKey" << 12345), _oldShardKey.getKeyPattern().globalMax()),
    };
    const std::vector<ChunkRange> _newChunkRanges = {
        ChunkRange(_newShardKey.getKeyPattern().globalMin(), BSON("newShardKey" << 0)),
        ChunkRange(BSON("newShardKey" << 0), _newShardKey.getKeyPattern().globalMax()),
    };

protected:
    std::vector<ShardId> getShardIds() const override {
        return {shardId0, shardId1};
    }

    const ShardId shardId0{"shard0000"};
    const ShardId shardId1{"shard0001"};

    const std::map<ShardId, int64_t> documentsToCopy{
        {shardId0, 65},
        {shardId1, 55},
    };

    const std::map<ShardId, int64_t> documentsDelta{
        {shardId0, 10},
        {shardId1, 20},
    };

private:
    unittest::ServerParameterGuard _validationsFeatureFlag{
        "featureFlagReshardingPrePostConditionsValidations", true};
    unittest::ServerParameterGuard _validationsServerParameter{
        "reshardingPerformPrePostConditionValidations", true};
};

class ReshardingCoordinatorServiceTest : public ReshardingCoordinatorServiceTestBase {
public:
    using enum ExternalStateForTest::ExternalFunction;

    ExternalStateForTest::Options getExternalStateOptions() const override {
        return {.documentsToCopy = documentsToCopy, .documentsDelta = documentsDelta};
    }

    std::set<ShardId> getParticipantShardIds() {
        const auto shardIds = getShardIds();
        return {shardIds.begin(), shardIds.end()};
    }

    void assertNoInitializeCommandSent() {
        ASSERT_EQ(rpcRunner()->getDonorInitializeCommandCount(), 0);
        ASSERT_EQ(rpcRunner()->getRecipientInitializeCommandCount(), 0);
    }

    /**
     * Verifies that the operation was aborted on every participant shard, whether or not it was
     * informed of the operation, and that the abort cleaned up after it and left the collection as
     * it was.
     */
    void assertAbortedOnAllParticipantsAndCleanedUp(OperationContext* opCtx) {
        ASSERT_EQ(rpcRunner()->getAbortTargetShards(), getParticipantShardIds());
        checkCoordinatorDocumentRemoved(opCtx);

        const auto collectionEntry = getCollectionCatalogEntry(opCtx);
        ASSERT_TRUE(collectionEntry.getAllowChunkOperations());
        ASSERT_BSONOBJ_EQ(collectionEntry.getKeyPattern().toBSON(), _oldShardKey.toBSON());
        ASSERT_EQ(collectionEntry.getUuid(), _originalUUID);
    }

    /**
     * Fails over a coordinator that persisted kPreparingToDonate but has not informed any
     * participant, and returns the recovered coordinator, paused in its initialization chain by
     * pauseAfterInsertCoordinatorDoc, which the caller must disable. The causality barrier of the
     * recovered coordinator has not run yet, so the caller can queue a failure for it.
     */
    std::shared_ptr<ReshardingCoordinator> recoverCoordinatorPausedInInitialization() {
        auto opCtx = operationContext();
        PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                          CoordinatorStateEnum::kPreparingToDonate};

        // Stop the coordinator once it persisted kPreparingToDonate, before it informs a
        // participant.
        auto pauseBeforeTellDonorToRefresh =
            globalFailPointRegistry().find("pauseBeforeTellDonorToRefresh");
        auto timesEnteredTellFailPoint =
            pauseBeforeTellDonorToRefresh->setMode(FailPoint::alwaysOn, 0);

        auto coordinator = initializeAndGetCoordinator();
        auto instanceId =
            BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName << _reshardingUUID);

        stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
        stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
        waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
        pauseBeforeTellDonorToRefresh->waitForTimesEntered(timesEnteredTellFailPoint + 1);

        stepDown(opCtx);
        pauseBeforeTellDonorToRefresh->setMode(FailPoint::off, 0);
        const auto deposedCoordinatorStatus = coordinator->getCompletionFuture().getNoThrow();
        ASSERT_EQ(deposedCoordinatorStatus, ErrorCodes::CallbackCanceled)
            << deposedCoordinatorStatus;
        coordinator.reset();

        // The deposed coordinator resumes from its pause once it is deposed, and must not inform
        // a participant.
        assertNoInitializeCommandSent();

        auto pauseAfterInsertCoordinatorDoc =
            globalFailPointRegistry().find("pauseAfterInsertCoordinatorDoc");
        auto timesEnteredFailPoint =
            pauseAfterInsertCoordinatorDoc->setMode(FailPoint::alwaysOn, 0);
        stepUp(opCtx);
        pauseAfterInsertCoordinatorDoc->waitForTimesEntered(timesEnteredFailPoint + 1);
        return getCoordinator(opCtx, instanceId);
    }

    /**
     * Makes every Initialize command fail with a non-retryable error. A test in which no
     * participant may be informed uses it so that a coordinator which informs one anyway aborts
     * with this error instead of carrying on. The test then fails on the unexpected abort reason
     * instead of waiting for an operation that never completes.
     */
    void failInitializeCommandsOnAllParticipants() {
        const Status error(ErrorCodes::InvalidOptions,
                           "Simulating a shard that must not be informed");
        for (const auto& shardId : getParticipantShardIds()) {
            rpcRunner()->failCommandOnShard(
                ShardsvrReshardDonorInitialize::kCommandName, shardId, error);
            rpcRunner()->failCommandOnShard(
                ShardsvrReshardRecipientInitialize::kCommandName, shardId, error);
        }
    }
};

class ReshardingCoordinatorServiceCriticalSectionWithBlockingDeltaTest
    : public ReshardingCoordinatorServiceTestBase {
public:
    ExternalStateForTest::Options getExternalStateOptions() const override {
        return {.documentsToCopy = documentsToCopy,
                .documentsDelta = documentsDelta,
                .blockInGetDocumentsDelta = true};
    }
};

TEST_F(ReshardingCoordinatorServiceCriticalSectionWithBlockingDeltaTest,
       CriticalSectionTimeoutAbortsWhileDeltaFetchIsInProgress) {
    // The critical section timer is armed before the delta collector is launched, so a short
    // timeout can abort resharding before the delta fetch ever starts. Keep the real timer from
    // firing and abort with the timeout reason once the delta fetch is known to be stuck.
    unittest::ServerParameterGuard criticalSectionTimeout{"reshardingCriticalSectionTimeoutMillis",
                                                          durationCount<Milliseconds>(Hours{1})};

    PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                      CoordinatorStateEnum::kAborting};
    auto opCtx = operationContext();

    auto reshardingOptions = makeDefaultReshardingOptions();
    reshardingOptions.performVerification = true;

    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   reshardingOptions);

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
    makeDonorsReadyToDonateWithAssert(opCtx);

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);
    makeRecipientsFinishedCloningWithAssert(opCtx);
    coordinator->onOkayToEnterCritical();

    externalState()->waitUntilBlockedInGetDocumentsDelta(opCtx);
    coordinator->abort(
        {resharding::kCriticalTimeoutAbortReason, resharding::AbortType::kAbortWithQuiesce});

    stateTransitionsGuard.wait(CoordinatorStateEnum::kAborting);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kAborting);

    ASSERT_THROWS_CODE(coordinator->getCompletionFuture().get(opCtx),
                       DBException,
                       ErrorCodes::ReshardingCriticalSectionTimeout);
}

class ReshardingCoordinatorServiceWithBlockingDocumentsToCopyTest
    : public ReshardingCoordinatorServiceTestBase {
public:
    ExternalStateForTest::Options getExternalStateOptions() const override {
        return {.documentsToCopy = documentsToCopy,
                .documentsDelta = documentsDelta,
                .blockInGetDocumentsToCopy = true};
    }
};

TEST_F(ReshardingCoordinatorServiceWithBlockingDocumentsToCopyTest,
       VerificationSkippedWhenFetchDocumentsToCopyTimesOut) {
    // Set the timeout to 0 so the timer fires immediately while fetch is blocked.
    unittest::ServerParameterGuard fetchTimeout{"reshardingFetchDocumentsToCopyTimeoutSecs", 0};

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   makeDefaultReshardingOptions());

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
    makeDonorsReadyToDonateWithAssert(opCtx);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);
    externalState()->waitUntilBlockedInGetDocumentsToCopy(opCtx);
    makeRecipientsFinishedCloningWithAssert(opCtx);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);

    ASSERT_EQ(externalState()->getVerifyClonedCollectionCallCount(), 0);
    auto coordinatorDoc = getCoordinatorDoc(opCtx);
    for (const auto& donorShard : coordinatorDoc.getDonorShards()) {
        ASSERT_FALSE(donorShard.getDocumentsToCopy().has_value());
    }

    coordinator->onOkayToEnterCritical();
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kBlockingWrites);
    makeRecipientsBeInStrictConsistencyWithAssert(opCtx);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCommitting);

    makeDonorsProceedToDoneWithAssert(opCtx);
    makeRecipientsProceedToDoneWithAssert(opCtx);
    ASSERT_OK(coordinator->getCompletionFuture().getNoThrow());
}

TEST_F(ReshardingCoordinatorServiceWithBlockingDocumentsToCopyTest,
       FetchCancelledWhenCoordinatorAbortsDuringCloning) {
    // When the coordinator aborts during kCloning, the in-flight (blocked) fetch must not write
    // to the coordinator doc.
    PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                      CoordinatorStateEnum::kAborting};
    auto opCtx = operationContext();

    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   makeDefaultReshardingOptions());

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
    makeDonorsReadyToDonateWithAssert(opCtx);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);
    externalState()->waitUntilBlockedInGetDocumentsToCopy(opCtx);

    // Abort while the fetch is in-progress and blocked by the fixture.
    coordinator->abort({resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});
    stateTransitionsGuard.wait(CoordinatorStateEnum::kAborting);

    auto coordinatorDoc = getCoordinatorDoc(opCtx);
    for (const auto& donorShard : coordinatorDoc.getDonorShards()) {
        ASSERT_FALSE(donorShard.getDocumentsToCopy().has_value());
    }

    stateTransitionsGuard.unset(CoordinatorStateEnum::kAborting);
    ASSERT_THROWS_CODE(coordinator->getCompletionFuture().get(opCtx),
                       DBException,
                       ErrorCodes::ReshardCollectionAborted);
    checkCoordinatorDocumentRemoved(opCtx);
}

TEST_F(ReshardingCoordinatorServiceWithBlockingDocumentsToCopyTest,
       TearDownWhileFetchDocumentsToCopyIsBlocked) {
    // Returns while the coordinator is still running and its fetch is blocked, without stepping
    // down or completing resharding, so the fixture teardown must quiesce the coordinator.
    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   makeDefaultReshardingOptions());

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
    makeDonorsReadyToDonateWithAssert(opCtx);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);
    externalState()->waitUntilBlockedInGetDocumentsToCopy(opCtx);
}

TEST_F(ReshardingCoordinatorServiceTest, VerificationRunsWhenFetchDocumentsToCopySucceeds) {
    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   makeDefaultReshardingOptions());

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
    makeDonorsReadyToDonateWithAssert(opCtx);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);
    makeRecipientsFinishedCloningWithAssert(opCtx);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);

    ASSERT_EQ(externalState()->getVerifyClonedCollectionCallCount(), 1);
    auto coordinatorDoc = getCoordinatorDoc(opCtx);
    for (const auto& donorShard : coordinatorDoc.getDonorShards()) {
        ASSERT_TRUE(donorShard.getDocumentsToCopy().has_value());
    }

    stepDown(opCtx);
    ASSERT_EQ(coordinator->getCompletionFuture().getNoThrow(), ErrorCodes::CallbackCanceled);
}

TEST_F(ReshardingCoordinatorServiceTest, ReshardingCoordinatorSuccessfullyTransitionsTokDone) {
    runReshardingToCompletion();
    // Positive control for the clone command counter used by the failed-cloning test.
    ASSERT_GT(rpcRunner()->getRecipientCloneCommandCount(), 0);
}

TEST_F(ReshardingCoordinatorServiceTest, ReshardingCoordinatorTransitionsTokDoneWithInterrupt) {
    auto reshardingOptions = makeDefaultReshardingOptions();
    reshardingOptions.performVerification = true;
    const auto interrupt = [this] {
        killAllReshardingCoordinatorOps();
    };
    runReshardingToCompletion(
        TransitionFunctionMap{{CoordinatorStateEnum::kPreparingToDonate, interrupt},
                              {CoordinatorStateEnum::kCloning, interrupt},
                              {CoordinatorStateEnum::kApplying, interrupt},
                              {CoordinatorStateEnum::kBlockingWrites, interrupt}},
        /*stateTransitionsGuard=*/nullptr,
        {CoordinatorStateEnum::kPreparingToDonate,
         CoordinatorStateEnum::kCloning,
         CoordinatorStateEnum::kApplying,
         CoordinatorStateEnum::kBlockingWrites,
         CoordinatorStateEnum::kCommitting},
        reshardingOptions);
}

TEST_F(ReshardingCoordinatorServiceTest,
       ReshardingCoordinatorTransitionsTokDoneWithTransactionFailWC) {
    const auto failNextTransaction = [] {
        globalFailPointRegistry()
            .find("shardingCatalogManagerWithTransactionFailWCAfterCommit")
            ->setMode(FailPoint::nTimes, 1);
    };
    // PauseDuringStateTransitions relies on updates to the coordinator state document on disk to
    // decide when to unpause. kInitializing is the initial state written to disk (i.e. not an
    // update), but we still want to verify correct behavior if the transaction to transition to
    // kInitializing fails, so call failNextTransaction() before calling
    // runReshardingToCompletion().
    failNextTransaction();
    runReshardingToCompletion(
        TransitionFunctionMap{{CoordinatorStateEnum::kPreparingToDonate, failNextTransaction},
                              {CoordinatorStateEnum::kCloning, failNextTransaction},
                              {CoordinatorStateEnum::kApplying, failNextTransaction},
                              {CoordinatorStateEnum::kBlockingWrites, failNextTransaction}});
}

TEST_F(ReshardingCoordinatorServiceTest, StepDownStepUpDuringInitializing) {
    PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                      CoordinatorStateEnum::kPreparingToDonate};

    auto opCtx = operationContext();
    auto pauseAfterInsertCoordinatorDoc =
        globalFailPointRegistry().find("pauseAfterInsertCoordinatorDoc");
    auto timesEnteredFailPoint = pauseAfterInsertCoordinatorDoc->setMode(FailPoint::alwaysOn, 0);

    auto reshardingOptions = makeDefaultReshardingOptions();
    auto doc = insertStateAndCatalogEntries(
        CoordinatorStateEnum::kUnused, _originalEpoch, reshardingOptions);

    makeAndInsertChunksForDonorShard(_originalUUID,
                                     _originalEpoch,
                                     _originalTimestamp,
                                     _oldShardKey,
                                     reshardingOptions.donorShardIds);

    auto initialChunks = makeChunks(_reshardingUUID,
                                    _tempEpoch,
                                    _tempTimestamp,
                                    _newShardKey,
                                    reshardingOptions.recipientShardIds);

    std::vector<ReshardedChunk> presetReshardedChunks;
    for (const auto& chunk : initialChunks) {
        presetReshardedChunks.emplace_back(chunk.getShard(), chunk.getMin(), chunk.getMax());
    }

    doc.setPresetReshardedChunks(presetReshardedChunks);

    (void)ReshardingCoordinator::getOrCreate(opCtx, _service, doc.toBSON(), FixedFCVRegion{opCtx});
    auto instanceId =
        BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

    pauseAfterInsertCoordinatorDoc->waitForTimesEntered(timesEnteredFailPoint + 1);

    auto coordinator = getCoordinator(opCtx, instanceId);
    stepDown(opCtx);
    pauseAfterInsertCoordinatorDoc->setMode(FailPoint::off, 0);
    ASSERT_EQ(coordinator->getCompletionFuture().getNoThrow(), ErrorCodes::CallbackCanceled);

    coordinator.reset();
    stepUp(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);

    // Ensure that promises are not fulfilled on the new coordinator.
    auto newCoordinator = getCoordinator(opCtx, instanceId);
    auto newObserver = newCoordinator->getObserver();
    ASSERT_FALSE(newObserver->awaitAllDonorsReadyToDonate().isReady());
    ASSERT_FALSE(newObserver->awaitAllRecipientsFinishedCloning().isReady());
    ASSERT_FALSE(newObserver->awaitAllRecipientsInStrictConsistency().isReady());
    ASSERT_FALSE(newObserver->awaitAllDonorsDone().isReady());
    ASSERT_FALSE(newObserver->awaitAllRecipientsDone().isReady());

    stepDown(opCtx);
    ASSERT_EQ(newCoordinator->getCompletionFuture().getNoThrow(), ErrorCodes::CallbackCanceled);
}

/**
 * Test stepping down right when coordinator doc is being updated. Causing the change to be
 * rolled back and redo the work again on step up.
 */
TEST_F(ReshardingCoordinatorServiceTest, StepDownStepUpEachTransition) {
    const std::vector<CoordinatorStateEnum> coordinatorStates{
        // Skip kInitializing, as we don't write that state transition to storage.
        CoordinatorStateEnum::kPreparingToDonate,
        CoordinatorStateEnum::kCloning,
        CoordinatorStateEnum::kApplying,
        CoordinatorStateEnum::kBlockingWrites,
        CoordinatorStateEnum::kCommitting};
    PauseDuringStateTransitions stateTransitionsGuard{controller(), coordinatorStates};

    auto reshardingOptions = makeDefaultReshardingOptions();
    auto doc = insertStateAndCatalogEntries(
        CoordinatorStateEnum::kUnused, _originalEpoch, reshardingOptions);
    auto opCtx = operationContext();
    makeAndInsertChunksForDonorShard(_originalUUID,
                                     _originalEpoch,
                                     _originalTimestamp,
                                     _oldShardKey,
                                     reshardingOptions.donorShardIds);

    auto initialChunks = makeChunks(_reshardingUUID,
                                    _tempEpoch,
                                    _tempTimestamp,
                                    _newShardKey,
                                    reshardingOptions.recipientShardIds);

    std::vector<ReshardedChunk> presetReshardedChunks;
    for (const auto& chunk : initialChunks) {
        presetReshardedChunks.emplace_back(chunk.getShard(), chunk.getMin(), chunk.getMax());
    }

    doc.setPresetReshardedChunks(presetReshardedChunks);

    (void)ReshardingCoordinator::getOrCreate(opCtx, _service, doc.toBSON(), FixedFCVRegion{opCtx});
    auto instanceId =
        BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

    for (const auto state : coordinatorStates) {
        auto coordinator = getCoordinator(opCtx, instanceId);

        LOGV2(5093701, "Running step down test case", "stepDownAfter"_attr = idl::serialize(state));

        switch (state) {
            case CoordinatorStateEnum::kCloning: {
                makeDonorsReadyToDonateWithAssert(opCtx);
                break;
            }

            case CoordinatorStateEnum::kApplying: {
                makeRecipientsFinishedCloningWithAssert(opCtx);
                break;
            }

            case CoordinatorStateEnum::kBlockingWrites: {
                // Pretend that the recipients are already ready to commit.
                coordinator->onOkayToEnterCritical();
                break;
            }

            case CoordinatorStateEnum::kCommitting: {
                makeRecipientsBeInStrictConsistencyWithAssert(opCtx);
                break;
            }

            default:
                break;
        }

        stateTransitionsGuard.wait(state);

        stepDown(opCtx);

        ASSERT_EQ(coordinator->getCompletionFuture().getNoThrow(), ErrorCodes::CallbackCanceled);

        coordinator.reset();

        stepUp(opCtx);

        stateTransitionsGuard.unset(state);

        if (state == CoordinatorStateEnum::kBlockingWrites) {
            // We have to fake this again as the effects are not persistent.
            coordinator = getCoordinator(opCtx, instanceId);
            coordinator->onOkayToEnterCritical();
        }

        auto coordinatorDoc = getCoordinatorDoc(opCtx);
        checkDonorDocumentsToCopyMetrics(coordinatorDoc);
        checkDonorDocumentsFinalMetrics(coordinatorDoc);

        // 'done' state is never written to storage so don't wait for it.
        waitUntilCommittedCoordinatorDocReach(opCtx, state);
    }

    makeDonorsProceedToDoneWithAssert(opCtx);
    makeRecipientsProceedToDoneWithAssert(opCtx);

    // Join the coordinator if it has not yet been cleaned up.
    if (auto coordinator = getCoordinatorIfExists(opCtx, instanceId)) {
        coordinator->getCompletionFuture().get(opCtx);
    }

    {
        DBDirectClient client(opCtx);

        // config.chunks should have been moved to the new UUID
        FindCommandRequest findRequest{NamespaceString::kConfigsvrChunksNamespace};
        findRequest.setFilter(BSON(ChunkType::collectionUUID() << doc.getReshardingUUID()));
        auto chunkCursor = client.find(std::move(findRequest));
        std::vector<ChunkType> foundChunks;
        while (chunkCursor->more()) {
            auto d = uassertStatusOK(ChunkType::parseFromConfigBSON(
                chunkCursor->nextSafe().getOwned(), _originalEpoch, _originalTimestamp));
            foundChunks.push_back(d);
        }
        ASSERT_EQUALS(foundChunks.size(), initialChunks.size());

        // config.collections should not have the document with the old UUID.
        std::vector<ChunkType> foundCollections;
        auto collection =
            client.findOne(NamespaceString::kConfigsvrCollectionsNamespace,
                           BSON(CollectionType::kNssFieldName << doc.getSourceNss().ns_forTest()));

        ASSERT_EQUALS(collection.isEmpty(), false);
        ASSERT_EQUALS(
            UUID::parse(collection.getField(CollectionType::kUuidFieldName)).getValue().toString(),
            doc.getReshardingUUID().toString());
    }
}

TEST_F(ReshardingCoordinatorServiceTest, ReportForCurrentOpAfterCompletion) {
    auto pauseAfterInsertCoordinatorDoc =
        globalFailPointRegistry().find("pauseAfterInsertCoordinatorDoc");
    auto timesEnteredFailPoint = pauseAfterInsertCoordinatorDoc->setMode(FailPoint::alwaysOn);

    auto coordinator = initializeAndGetCoordinator();
    auto instanceId =
        BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName << _reshardingUUID);

    // Wait until we know we've inserted the coordinator doc, but before the coordinator contacts
    // any participants so that the coordinator does not have to "wait" for participants to abort
    // before finishing aborting itself
    pauseAfterInsertCoordinatorDoc->waitForTimesEntered(timesEnteredFailPoint + 1);

    // Force a failover, and wait for the state machine to fulfill the completion promise. At this
    // point, the resharding metrics will have been unregistered from the cumulative metrics.
    stepDown(operationContext());
    pauseAfterInsertCoordinatorDoc->setMode(FailPoint::off);
    ASSERT_EQ(coordinator->getCompletionFuture().getNoThrow(), ErrorCodes::CallbackCanceled);

    // Now call step up. The old coordinator object has not yet been destroyed because we still hold
    // a shared pointer to it ('coordinator') - this can happen in production after a failover if a
    // state machine is slow to clean up. Wait for the coordinator to have started, but again don't
    // let it move to a state where it contacts participants.
    auto pauseBeforeCTHolderInitialization =
        globalFailPointRegistry().find("pauseBeforeCTHolderInitialization");
    timesEnteredFailPoint = pauseBeforeCTHolderInitialization->setMode(FailPoint::alwaysOn);

    stepUp(operationContext());
    pauseBeforeCTHolderInitialization->waitForTimesEntered(timesEnteredFailPoint + 1);

    // Assert that the old coordinator object will return a currentOp report, because the resharding
    // metrics still exist on the coordinator object itelf.
    ASSERT(coordinator->reportForCurrentOp(
        MongoProcessInterface::CurrentOpConnectionsMode::kExcludeIdle,
        MongoProcessInterface::CurrentOpSessionsMode::kIncludeIdle));

    // Ensure a new coordinator can start and register resharding metrics, despite the "zombie"
    // state machine still existing.
    auto newCoordinator = getCoordinator(operationContext(), instanceId);
    ASSERT_NE(coordinator, newCoordinator);

    // No need to finish the resharding op, so we just cancel the op.
    newCoordinator->abort({resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});
    pauseBeforeCTHolderInitialization->setMode(FailPoint::off);
    newCoordinator->getCompletionFuture().wait();
}

TEST_F(ReshardingCoordinatorServiceTest, ReshardingCoordinatorFailsIfMigrationNotAllowed) {
    auto reshardingOptions = makeDefaultReshardingOptions();
    auto doc = insertStateAndCatalogEntries(
        CoordinatorStateEnum::kUnused, _originalEpoch, reshardingOptions);
    auto opCtx = operationContext();
    makeAndInsertChunksForDonorShard(_originalUUID,
                                     _originalEpoch,
                                     _originalTimestamp,
                                     _oldShardKey,
                                     reshardingOptions.donorShardIds);

    auto initialChunks = makeChunks(_reshardingUUID,
                                    _tempEpoch,
                                    _tempTimestamp,
                                    _newShardKey,
                                    reshardingOptions.recipientShardIds);

    std::vector<ReshardedChunk> presetReshardedChunks;
    for (const auto& chunk : initialChunks) {
        presetReshardedChunks.emplace_back(chunk.getShard(), chunk.getMin(), chunk.getMax());
    }

    doc.setPresetReshardedChunks(presetReshardedChunks);

    {
        DBDirectClient client(opCtx);
        client.update(
            NamespaceString::kConfigsvrCollectionsNamespace,
            BSON(CollectionType::kNssFieldName << _originalNss.ns_forTest()),
            BSON("$set" << BSON(CollectionType::kAllowChunkOperationsFieldName << false)));
    }

    auto coordinator =
        ReshardingCoordinator::getOrCreate(opCtx, _service, doc.toBSON(), FixedFCVRegion{opCtx});
    ASSERT_THROWS_CODE(coordinator->getCompletionFuture().get(opCtx), DBException, 13050500);

    // Check that reshardCollection keeps allowChunkOperations setting intact.
    {
        DBDirectClient client(opCtx);
        CollectionType collDoc(
            client.findOne(NamespaceString::kConfigsvrCollectionsNamespace,
                           BSON(CollectionType::kNssFieldName << _originalNss.ns_forTest())));
        ASSERT_FALSE(collDoc.getAllowChunkOperations());
    }
}

TEST_F(ReshardingCoordinatorServiceTest,
       AllowChunkOperationsRestoredOnAbortBeforeInitializationCompletes) {
    auto fpAfterStopMigrations =
        globalFailPointRegistry().find("pauseAfterStoppingActiveMigrations");
    auto timesEnteredFailPoint = fpAfterStopMigrations->setMode(FailPoint::alwaysOn, 0);
    auto coordinator = initializeAndGetCoordinator();
    fpAfterStopMigrations->waitForTimesEntered(timesEnteredFailPoint + 1);

    ASSERT_FALSE(getCollectionCatalogEntry(operationContext()).getAllowChunkOperations());

    coordinator->abort({resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});
    fpAfterStopMigrations->setMode(FailPoint::off, 0);
    coordinator->getCompletionFuture().wait();

    ASSERT_TRUE(getCollectionCatalogEntry(operationContext()).getAllowChunkOperations());
}

TEST_F(ReshardingCoordinatorServiceTest, MultipleReshardingOperationsFail) {
    const std::vector<CoordinatorStateEnum> states = {CoordinatorStateEnum::kPreparingToDonate,
                                                      CoordinatorStateEnum::kCloning,
                                                      CoordinatorStateEnum::kApplying,
                                                      CoordinatorStateEnum::kBlockingWrites,
                                                      CoordinatorStateEnum::kCommitting};

    auto stateTransitionsGuard =
        std::make_unique<PauseDuringStateTransitions>(controller(), states);
    auto coordinator = initializeAndGetCoordinator();

    // Asserts that a resharding op with same namespace and same shard key fails with
    // ReshardingCoordinatorServiceConflictingOperationInProgress
    ASSERT_THROWS_WITH_CHECK(
        initializeAndGetCoordinator(
            UUID::gen(), _originalNss, _tempNss, _newShardKey, UUID::gen(), _oldShardKey),
        DBException,
        [&](const DBException& ex) {
            ASSERT_EQ(ex.code(),
                      ErrorCodes::ReshardingCoordinatorServiceConflictingOperationInProgress);
            ASSERT_EQ(ex.extraInfo<ReshardingCoordinatorServiceConflictingOperationInProgressInfo>()
                          ->getInstance(),
                      coordinator);
        });

    // Asserts that a resharding op with different namespace and different shard key fails with
    // ConflictingOperationInProgress.
    ASSERT_THROWS_CODE(
        initializeAndGetCoordinator(UUID::gen(),
                                    NamespaceString::createNamespaceString_forTest("db.moo"),
                                    NamespaceString::createNamespaceString_forTest(
                                        "db.system.resharding." + UUID::gen().toString()),
                                    ShardKeyPattern(BSON("shardKeyV1" << 1)),
                                    UUID::gen(),
                                    ShardKeyPattern(BSON("shardKeyV2" << 1))),
        DBException,
        ErrorCodes::ConflictingOperationInProgress);

    // Asserts that a resharding op with same namespace and different shard key fails with
    // ConflictingOperationInProgress.
    ASSERT_THROWS_CODE(
        initializeAndGetCoordinator(UUID::gen(),
                                    _originalNss,
                                    NamespaceString::createNamespaceString_forTest(
                                        "db.system.resharding." + UUID::gen().toString()),
                                    ShardKeyPattern(BSON("shardKeyV1" << 1)),
                                    UUID::gen(),
                                    _oldShardKey),
        DBException,
        ErrorCodes::ConflictingOperationInProgress);

    runReshardingToCompletion(TransitionFunctionMap{}, std::move(stateTransitionsGuard));
}

TEST_F(ReshardingCoordinatorServiceTest, GetOrCreateCoordinatorJoinsRunningOperation) {
    auto service = checked_cast<ReshardingCoordinatorService*>(_service);
    const auto makeRequestedDoc = [&](const ShardKeyPattern& newShardKey) {
        return insertStateAndCatalogEntries(CoordinatorStateEnum::kUnused,
                                            _originalEpoch,
                                            UUID::gen(),
                                            _originalNss,
                                            _tempNss,
                                            newShardKey,
                                            makeDefaultReshardingOptions());
    };

    auto stateTransitionsGuard = std::make_unique<PauseDuringStateTransitions>(
        controller(), defaultReshardingCompletionStates());
    auto coordinator = initializeAndGetCoordinator();

    ASSERT_EQ(service->getOrCreateCoordinator(operationContext(),
                                              makeRequestedDoc(_newShardKey),
                                              FixedFCVRegion{operationContext()}),
              coordinator);

    ASSERT_THROWS_CODE(
        service->getOrCreateCoordinator(operationContext(),
                                        makeRequestedDoc(ShardKeyPattern(BSON("otherKey" << 1))),
                                        FixedFCVRegion{operationContext()}),
        DBException,
        ErrorCodes::ReshardCollectionInProgress);

    runReshardingToCompletion(TransitionFunctionMap{}, std::move(stateTransitionsGuard));
}

class ReshardingCoordinatorServiceConcurrentReshardingTest
    : public ReshardingCoordinatorServiceTest {
public:
    void setUp() override {
        ReshardingCoordinatorServiceTest::setUp();
        _concurrentReshardingFeatureFlagController.emplace("featureFlagConcurrentResharding", true);
        _failPoint = globalFailPointRegistry().find("pauseAfterStoppingActiveMigrations");
        _timesEntered = _failPoint->setMode(FailPoint::alwaysOn, 0);
        _parkedCoordinators.push_back(initializeAndGetCoordinator());
        _failPoint->waitForTimesEntered(++_timesEntered);
    }

protected:
    std::shared_ptr<ReshardingCoordinator> startReshardingOn(
        const NamespaceString& nss,
        const ShardKeyPattern& oldShardKey = ShardKeyPattern(BSON("shardKeyV2" << 1))) {
        return initializeAndGetCoordinator(UUID::gen(),
                                           nss,
                                           NamespaceString::createNamespaceString_forTest(
                                               "db.system.resharding." + UUID::gen().toString()),
                                           ShardKeyPattern(BSON("shardKeyV1" << 1)),
                                           UUID::gen(),
                                           oldShardKey);
    }

    void startParkedReshardingOn(const NamespaceString& nss) {
        auto coordinator = startReshardingOn(nss);
        _failPoint->waitForTimesEntered(++_timesEntered);
        _parkedCoordinators.push_back(std::move(coordinator));
    }

    void abortAllParkedAndWait() {
        for (auto& coordinator : _parkedCoordinators) {
            coordinator->abort(
                {resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});
        }
        _failPoint->setMode(FailPoint::off, 0);
        for (auto& coordinator : _parkedCoordinators) {
            coordinator->getCompletionFuture().wait();
        }
        _parkedCoordinators.clear();
        _failPoint->setMode(FailPoint::alwaysOn, 0);
    }

private:
    boost::optional<unittest::ServerParameterGuard> _concurrentReshardingFeatureFlagController;
    FailPoint* _failPoint = nullptr;
    FailPoint::EntryCountT _timesEntered = 0;
    std::vector<std::shared_ptr<ReshardingCoordinator>> _parkedCoordinators;
};

TEST_F(ReshardingCoordinatorServiceConcurrentReshardingTest,
       ReshardingOperationsForDifferentNamespacesDoNotConflict) {
    startParkedReshardingOn(NamespaceString::createNamespaceString_forTest("db.moo"));

    ASSERT_THROWS_CODE(startReshardingOn(_originalNss, _oldShardKey),
                       DBException,
                       ErrorCodes::ConflictingOperationInProgress);

    abortAllParkedAndWait();
}

TEST_F(ReshardingCoordinatorServiceConcurrentReshardingTest,
       ConcurrentReshardingOperationsAreCappedByCoordinatorThreadPoolSize) {
    const size_t maxConcurrentReshardings = resharding::getMaxConcurrentReshardings();

    auto collectionNss = [](size_t i) {
        return NamespaceString::createNamespaceString_forTest("db.moo" + std::to_string(i));
    };

    for (size_t i = 1; i < maxConcurrentReshardings; ++i) {
        startParkedReshardingOn(collectionNss(i));
    }

    ASSERT_THROWS_CODE(startReshardingOn(collectionNss(maxConcurrentReshardings)),
                       DBException,
                       ErrorCodes::ConflictingOperationInProgress);

    abortAllParkedAndWait();

    startParkedReshardingOn(collectionNss(maxConcurrentReshardings));
    abortAllParkedAndWait();
}

TEST_F(ReshardingCoordinatorServiceTest, InstanceExecutorThreadsAreReleasedWhileQuiescing) {
    unittest::ServerParameterGuard quiescePeriodMillis{"reshardingCoordinatorQuiescePeriodMillis",
                                                       kOneDayMillis.count()};

    auto opCtx = operationContext();
    auto reshardingOptions = makeDefaultReshardingOptions();
    reshardingOptions.userReshardingUUID = UUID::gen();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   reshardingOptions);

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
    makeDonorsReadyToDonateWithAssert(opCtx);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);

    coordinator->abort({resharding::kUserAbortReason, resharding::AbortType::kAbortWithQuiesce});
    ASSERT_EQ(coordinator->getCompletionFuture().getNoThrow(),
              ErrorCodes::ReshardCollectionAborted);

    waitUntilNoInstanceExecutorThreads();
    ASSERT_FALSE(coordinator->getQuiescePeriodFinishedFuture().isReady());
}

TEST_F(ReshardingCoordinatorServiceTest, QuiescedInstanceRebuiltOnStepUpDoesNotConflict) {
    auto opCtx = operationContext();

    auto reshardingOptions = makeDefaultReshardingOptions();
    // A user-supplied resharding UUID is what enables the quiesce period.
    reshardingOptions.userReshardingUUID = UUID::gen();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   reshardingOptions);

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
    coordinator->abort({resharding::kUserAbortReason, resharding::AbortType::kAbortWithQuiesce});
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kQuiesced);

    stepDown(opCtx);
    coordinator.reset();

    // Rebuild the quiesced instance on step up and hold it early in its chain of work so that its
    // completion future is not ready yet.
    auto pauseBeforeCTHolderInitialization =
        globalFailPointRegistry().find("pauseBeforeCTHolderInitialization");
    auto timesEnteredFailPoint = pauseBeforeCTHolderInitialization->setMode(FailPoint::alwaysOn, 0);

    stepUp(opCtx);
    pauseBeforeCTHolderInitialization->waitForTimesEntered(timesEnteredFailPoint + 1);

    auto instanceId =
        BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName << _reshardingUUID);
    auto quiescedCoordinator = getCoordinator(opCtx, instanceId);
    ASSERT_TRUE(quiescedCoordinator->isRecoveryInQuiesce());
    ASSERT_FALSE(quiescedCoordinator->getCompletionFuture().isReady());

    // A resharding operation for a different namespace, with no user-supplied resharding UUID,
    // must not conflict with the quiesced one.
    auto newCoordinator =
        initializeAndGetCoordinator(UUID::gen(),
                                    NamespaceString::createNamespaceString_forTest("db.moo"),
                                    NamespaceString::createNamespaceString_forTest(
                                        "db.system.resharding." + UUID::gen().toString()),
                                    ShardKeyPattern(BSON("shardKeyV1" << 1)),
                                    UUID::gen(),
                                    ShardKeyPattern(BSON("shardKeyV2" << 1)));

    // Request the aborts before releasing it, then wait for completion, otherwise the new
    // instance can never make progress.
    newCoordinator->abort({resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});
    quiescedCoordinator->abort(
        {resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});
    pauseBeforeCTHolderInitialization->setMode(FailPoint::off, 0);

    ASSERT_EQ(newCoordinator->getCompletionFuture().getNoThrow(), resharding::kUserAbortReason);
    ASSERT_EQ(quiescedCoordinator->getCompletionFuture().getNoThrow(),
              resharding::kUserAbortReason);
    quiescedCoordinator->getQuiescePeriodFinishedFuture().wait();
}

TEST_F(ReshardingCoordinatorServiceTest, RetryOfQuiescedOperationJoinsItRegardlessOfInstanceOrder) {
    unittest::ServerParameterGuard quiescePeriodMillis{"reshardingCoordinatorQuiescePeriodMillis",
                                                       kOneDayMillis.count()};
    auto opCtx = operationContext();

    auto quiescedOptions = makeDefaultReshardingOptions();
    quiescedOptions.userReshardingUUID = UUID::gen();
    auto quiescedCoordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                           _originalNss,
                                                           _tempNss,
                                                           _newShardKey,
                                                           _originalUUID,
                                                           _oldShardKey,
                                                           quiescedOptions);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
    quiescedCoordinator->abort(
        {resharding::kUserAbortReason, resharding::AbortType::kAbortWithQuiesce});
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kQuiesced);
    quiescedCoordinator->getCompletionFuture().wait();

    // A completed instance does not stop another operation with a different user resharding UUID
    // from starting on the same namespace.
    auto activeStateTransitionsGuard = std::make_unique<PauseDuringStateTransitions>(
        controller(), std::vector{CoordinatorStateEnum::kPreparingToDonate});
    auto activeOptions = makeDefaultReshardingOptions();
    activeOptions.userReshardingUUID = UUID::gen();
    auto activeCoordinator = initializeAndGetCoordinator(UUID::gen(),
                                                         _originalNss,
                                                         _tempNss,
                                                         _newShardKey,
                                                         _originalUUID,
                                                         _oldShardKey,
                                                         activeOptions);

    auto retryOfQuiescedOperation = makeCoordinatorDoc(CoordinatorStateEnum::kUnused,
                                                       UUID::gen(),
                                                       _originalNss,
                                                       _tempNss,
                                                       _newShardKey,
                                                       quiescedOptions);

    auto* service = checked_cast<ReshardingCoordinatorService*>(_service);
    const std::vector<std::vector<const repl::PrimaryOnlyService::Instance*>> instanceOrders{
        {quiescedCoordinator.get(), activeCoordinator.get()},
        {activeCoordinator.get(), quiescedCoordinator.get()}};
    for (const auto& instances : instanceOrders) {
        ASSERT_THROWS_WITH_CHECK(
            service->checkIfConflictsWithOtherInstances(
                opCtx, retryOfQuiescedOperation.toBSON(), instances),
            DBException,
            [&](const DBException& ex) {
                ASSERT_EQ(ex.code(),
                          ErrorCodes::ReshardingCoordinatorServiceConflictingOperationInProgress);
                ASSERT_EQ(
                    ex.extraInfo<ReshardingCoordinatorServiceConflictingOperationInProgressInfo>()
                        ->getInstance(),
                    quiescedCoordinator);
            });
    }

    activeCoordinator->abort(
        {resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});
    quiescedCoordinator->abort(
        {resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});
    activeStateTransitionsGuard.reset();
    activeCoordinator->getCompletionFuture().wait();
    // The quiesced -> done transition runs after completion; finish it within this test.
    activeCoordinator->getQuiescePeriodFinishedFuture().wait();
    quiescedCoordinator->getQuiescePeriodFinishedFuture().wait();
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortDuringInitializingWithUserReshardingUUIDStillQuiesces) {
    auto opCtx = operationContext();
    unittest::ServerParameterGuard quiescePeriodMillis{"reshardingCoordinatorQuiescePeriodMillis",
                                                       kOneDayMillis.count()};

    auto pauseAfterInsertCoordinatorDoc =
        globalFailPointRegistry().find("pauseAfterInsertCoordinatorDoc");
    auto timesEnteredFailPoint = pauseAfterInsertCoordinatorDoc->setMode(FailPoint::alwaysOn, 0);

    auto reshardingOptions = makeDefaultReshardingOptions();
    reshardingOptions.userReshardingUUID = UUID::gen();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   reshardingOptions);

    // Abort while in initializing, before participants are chosen. A user resharding UUID still
    // routes the abort through kQuiesced, even though the abort skips the quiesce period.
    pauseAfterInsertCoordinatorDoc->waitForTimesEntered(timesEnteredFailPoint + 1);
    unittest::TassertGuard tassertGuard(0);
    coordinator->abort({resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});
    pauseAfterInsertCoordinatorDoc->setMode(FailPoint::off, 0);

    ASSERT_EQ(coordinator->getCompletionFuture().getNoThrow(), resharding::kUserAbortReason);
    coordinator->getQuiescePeriodFinishedFuture().wait();
    checkCoordinatorDocumentRemoved(opCtx);
}

TEST_F(ReshardingCoordinatorServiceTest, SuccessfullyAbortReshardOperationImmediately) {
    auto pauseBeforeCTHolderInitialization =
        globalFailPointRegistry().find("pauseBeforeCTHolderInitialization");
    auto timesEnteredFailPoint = pauseBeforeCTHolderInitialization->setMode(FailPoint::alwaysOn, 0);
    auto coordinator = initializeAndGetCoordinator();
    coordinator->abort({resharding::kUserAbortReason, resharding::AbortType::kAbortWithQuiesce});
    pauseBeforeCTHolderInitialization->waitForTimesEntered(timesEnteredFailPoint + 1);
    pauseBeforeCTHolderInitialization->setMode(FailPoint::off, 0);
    coordinator->getCompletionFuture().wait();
}

TEST_F(ReshardingCoordinatorServiceTest, AbortingReshardingOperationIncrementsMetrics) {
    auto pauseAfterInsertCoordinatorDoc =
        globalFailPointRegistry().find("pauseAfterInsertCoordinatorDoc");
    auto timesEnteredFailPoint = pauseAfterInsertCoordinatorDoc->setMode(FailPoint::alwaysOn, 0);
    auto coordinator = initializeAndGetCoordinator();
    pauseAfterInsertCoordinatorDoc->waitForTimesEntered(timesEnteredFailPoint + 1);
    coordinator->abort({resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});
    pauseAfterInsertCoordinatorDoc->setMode(FailPoint::off, 0);
    coordinator->getCompletionFuture().wait();

    BSONObjBuilder bob;
    ReshardingCumulativeMetrics::getForResharding(operationContext()->getServiceContext())
        ->reportForServerStatus(&bob);
    auto cumulativeMetricsBSON = bob.obj();

    ASSERT_EQ(cumulativeMetricsBSON["resharding"]["countStarted"].numberInt(), 1);
    ASSERT_EQ(cumulativeMetricsBSON["resharding"]["countCanceled"].numberInt(), 1);
}

TEST_F(ReshardingCoordinatorServiceTest, AbortTeardownRetriesResumeMigrationsBeforeRemovingDoc) {
    externalState()->pushResumeMigrationsError(ErrorCodes::InternalError);

    auto pauseAfterInsertCoordinatorDoc =
        globalFailPointRegistry().find("pauseAfterInsertCoordinatorDoc");
    auto timesEnteredFailPoint = pauseAfterInsertCoordinatorDoc->setMode(FailPoint::alwaysOn, 0);
    auto coordinator = initializeAndGetCoordinator();

    pauseAfterInsertCoordinatorDoc->waitForTimesEntered(timesEnteredFailPoint + 1);
    coordinator->abort({resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});
    pauseAfterInsertCoordinatorDoc->setMode(FailPoint::off, 0);

    coordinator->getCompletionFuture().wait();
    checkCoordinatorDocumentRemoved(operationContext());
}

TEST_F(ReshardingCoordinatorServiceTest, CommitTeardownRetriesResumeMigrationsBeforeRemovingDoc) {
    externalState()->pushResumeMigrationsError(ErrorCodes::InternalError);
    externalState()->pushResumeMigrationsError(ErrorCodes::HostUnreachable);

    runReshardingToCompletion();
    checkCoordinatorDocumentRemoved(operationContext());
}

TEST_F(ReshardingCoordinatorServiceTest, CoordinatorReturnsErrorCode) {
    const std::vector<CoordinatorStateEnum> states = {CoordinatorStateEnum::kPreparingToDonate,
                                                      CoordinatorStateEnum::kCloning,
                                                      CoordinatorStateEnum::kAborting};

    PauseDuringStateTransitions stateTransitionsGuard{controller(), states};

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);

    makeDonorsReadyToDonateWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCloning);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCloning);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);

    makeRecipientsReturnErrorWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kAborting);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kAborting);

    ASSERT_THROWS_CODE(coordinator->getCompletionFuture().get(opCtx),
                       DBException,
                       ErrorCodes::SnapshotUnavailable);
    BSONObjBuilder bob;
    ReshardingCumulativeMetrics::getForResharding(operationContext()->getServiceContext())
        ->reportForServerStatus(&bob);
    auto cumulativeMetricsBSON = bob.obj();

    ASSERT_EQ(cumulativeMetricsBSON["resharding"]["countStarted"].numberInt(), 1);
    ASSERT_EQ(cumulativeMetricsBSON["resharding"]["countFailed"].numberInt(), 1);
}

TEST_F(ReshardingCoordinatorServiceTest, CoordinatorReturnsErrorCodeAfterRestart) {
    const std::vector<CoordinatorStateEnum> states = {CoordinatorStateEnum::kPreparingToDonate,
                                                      CoordinatorStateEnum::kCloning,
                                                      CoordinatorStateEnum::kAborting};

    PauseDuringStateTransitions stateTransitionsGuard{controller(), states};

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);

    makeDonorsReadyToDonateWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCloning);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCloning);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);


    makeRecipientsReturnErrorWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kAborting);
    stepDown(opCtx);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kAborting);

    ASSERT_THROWS_WITH_CHECK(
        coordinator->getCompletionFuture().get(), DBException, [&](const DBException& ex) {
            ASSERT_TRUE(ex.code() == ErrorCodes::CallbackCanceled ||
                        ex.code() == ErrorCodes::InterruptedDueToReplStateChange);
        });

    coordinator.reset();
    stepUp(opCtx);

    auto instanceId =
        BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName << _reshardingUUID);
    coordinator = getCoordinator(opCtx, instanceId);

    ASSERT_THROWS_CODE(coordinator->getCompletionFuture().get(opCtx),
                       DBException,
                       ErrorCodes::SnapshotUnavailable);
}

TEST_F(ReshardingCoordinatorServiceTest, ZeroNumRecipientShardsNoInitialChunks) {
    auto donorShardIds = getShardIds();
    auto recipientShardIds = getShardIds();
    std::set<ShardId> recipientShardIdsNoInitialChunks = {};
    auto reshardingOptions =
        ReshardingOptions(donorShardIds, recipientShardIds, recipientShardIdsNoInitialChunks);

    runReshardingToCompletionAssertApproxToCopyMetrics(reshardingOptions);
}

TEST_F(ReshardingCoordinatorServiceTest, NonZeroNumRecipientShardsNoInitialChunks) {
    auto donorShardIds = getShardIds();
    auto recipientShardIds = getShardIds();
    std::set<ShardId> recipientShardIdsNoInitialChunks = {shardId0};
    auto reshardingOptions =
        ReshardingOptions(donorShardIds, recipientShardIds, recipientShardIdsNoInitialChunks);

    runReshardingToCompletionAssertApproxToCopyMetrics(reshardingOptions);
}

TEST_F(ReshardingCoordinatorServiceTest, CoordinatorHonorsCriticalSectionTimeoutAfterStepUp) {
    const std::vector<CoordinatorStateEnum> states = {
        CoordinatorStateEnum::kPreparingToDonate,
        CoordinatorStateEnum::kCloning,
        CoordinatorStateEnum::kApplying,
        CoordinatorStateEnum::kBlockingWrites,
        CoordinatorStateEnum::kAborting,
    };

    PauseDuringStateTransitions stateTransitionsGuard{controller(), states};

    auto opCtx = operationContext();

    auto reshardingOptions = makeDefaultReshardingOptions();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   reshardingOptions);
    auto instanceId =
        BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName << _reshardingUUID);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);

    makeDonorsReadyToDonateWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCloning);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCloning);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);

    makeRecipientsFinishedCloningWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kApplying);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kApplying);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);

    coordinator->onOkayToEnterCritical();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kBlockingWrites);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kBlockingWrites);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kBlockingWrites);

    stepDown(opCtx);

    coordinator.reset();

    // Reset the critical section timeout to earlier time to guarantee timeout event.
    auto coordDoc = getCoordinatorDoc(opCtx);
    auto expiresAt = coordDoc.getCriticalSectionExpiresAt();
    auto now = Date_t::now();
    invariant(expiresAt && expiresAt.value() > now);
    LOGV2_DEBUG(9697800, 5, "Resetting critical section expiry time", "expiresAt"_attr = now);

    BSONObj updates = BSON(
        "$set" << BSON(ReshardingCoordinatorDocument::kCriticalSectionExpiresAtFieldName << now));

    updateCoordinatorDoc(opCtx, coordDoc.getReshardingUUID(), updates);

    stepUp(opCtx);

    instanceId = BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName << _reshardingUUID);
    coordinator = getCoordinator(opCtx, instanceId);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kAborting);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kAborting);

    ASSERT_THROWS_CODE(coordinator->getCompletionFuture().get(opCtx),
                       DBException,
                       ErrorCodes::ReshardingCriticalSectionTimeout);
}

TEST_F(ReshardingCoordinatorServiceTest, ReshardingSendsCloneCmdNotRefresh) {
    const std::vector<CoordinatorStateEnum> states = {
        CoordinatorStateEnum::kPreparingToDonate,
    };

    auto pauseBeforeTellingRecipientsToClone =
        globalFailPointRegistry().find("reshardingPauseBeforeTellingRecipientsToClone");
    auto timesEnteredFailPoint =
        pauseBeforeTellingRecipientsToClone->setMode(FailPoint::alwaysOn, 0);

    PauseDuringStateTransitions stateTransitionsGuard{controller(), states};

    auto opCtx = operationContext();

    auto reshardingOptions = makeDefaultReshardingOptions();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   reshardingOptions);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);

    makeDonorsReadyToDonateWithAssert(opCtx);
    pauseBeforeTellingRecipientsToClone->waitForTimesEntered(timesEnteredFailPoint + 1);
    stepDown(opCtx);
    pauseBeforeTellingRecipientsToClone->setMode(FailPoint::off, 0);
}

TEST_F(ReshardingCoordinatorServiceTest, CausalityBarrierSkippedOnInitialRun) {
    runReshardingToCompletion();
    ASSERT_EQ(externalState()->getCausalityBarrierInvokeCount(), 0);
}

TEST_F(ReshardingCoordinatorServiceTest, CausalityBarrierInvokedOnRecovery) {
    runReshardingToCompletionWithFailoverAt(CoordinatorStateEnum::kPreparingToDonate);
    ASSERT_EQ(externalState()->getCausalityBarrierInvokeCount(), 1);
}

// A non-retryable failure of the causality barrier run by a coordinator recovered in
// kPreparingToDonate must abort the operation without informing participants.
TEST_F(ReshardingCoordinatorServiceTest, FailureAfterPreparingToDonateOnRecoveryAbortsOperation) {
    auto opCtx = operationContext();
    auto coordinator = recoverCoordinatorPausedInInitialization();
    externalState()->pushCausalityBarrierError(ErrorCodes::InternalError);
    failInitializeCommandsOnAllParticipants();

    globalFailPointRegistry().find("pauseAfterInsertCoordinatorDoc")->setMode(FailPoint::off, 0);

    auto completionStatus = coordinator->getCompletionFuture().getNoThrow();
    ASSERT_EQ(completionStatus, ErrorCodes::InternalError) << completionStatus;
    ASSERT_STRING_CONTAINS(completionStatus.reason(), "Simulating causality barrier failure");
    ASSERT_EQ(externalState()->getCausalityBarrierInvokeCount(), 1);

    assertNoInitializeCommandSent();
    assertAbortedOnAllParticipantsAndCleanedUp(opCtx);
}

// A retryable failure of the causality barrier must not abort the operation: the coordinator
// retries, and informs participants as it does without a failure.
TEST_F(ReshardingCoordinatorServiceTest,
       TransientFailureAfterPreparingToDonateOnRecoveryIsRetried) {
    auto opCtx = operationContext();
    auto coordinator = recoverCoordinatorPausedInInitialization();
    externalState()->pushCausalityBarrierError(ErrorCodes::HostUnreachable);

    globalFailPointRegistry().find("pauseAfterInsertCoordinatorDoc")->setMode(FailPoint::off, 0);
    makeDonorsReadyToDonateWithAssert(opCtx);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);

    // The barrier failed once and succeeded on the retry, and the operation was not aborted.
    ASSERT_EQ(externalState()->getCausalityBarrierInvokeCount(), 2);
    ASSERT_TRUE(rpcRunner()->getAbortTargetShards().empty());

    // The recovered coordinator informs participants after the retry.
    ASSERT_GT(rpcRunner()->getDonorInitializeCommandCount(), 0);
    ASSERT_GT(rpcRunner()->getRecipientInitializeCommandCount(), 0);

    coordinator->abort({resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});
    ASSERT_EQ(coordinator->getCompletionFuture().getNoThrow(),
              ErrorCodes::ReshardCollectionAborted);
}

// Complements SkipsParticipantWaitOnAbort by aborting a coordinator that recovered after a failover
// and is still initializing. The abort must not inform participants of the operation.
TEST_F(ReshardingCoordinatorServiceTest,
       UserAbortOfRecoveredCoordinatorPausedInInitializationReturnsAbortReason) {
    auto opCtx = operationContext();
    auto coordinator = recoverCoordinatorPausedInInitialization();

    coordinator->abort({resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});
    globalFailPointRegistry().find("pauseAfterInsertCoordinatorDoc")->setMode(FailPoint::off, 0);

    auto completionStatus = coordinator->getCompletionFuture().getNoThrow();
    ASSERT_EQ(completionStatus, ErrorCodes::ReshardCollectionAborted) << completionStatus;

    assertNoInitializeCommandSent();
    assertAbortedOnAllParticipantsAndCleanedUp(opCtx);
}

// A coordinator that fails to initialize one recipient with a non-retryable error aborts the
// operation, and the abort still reaches every participant shard, including that recipient.
TEST_F(ReshardingCoordinatorServiceTest,
       UnrecoverableInitializeFailureOnSomeRecipientsAbortsOperation) {
    auto opCtx = operationContext();
    rpcRunner()->failCommandOnShard(
        ShardsvrReshardRecipientInitialize::kCommandName,
        makeDefaultReshardingOptions().recipientShardIds.back(),
        Status(ErrorCodes::InternalError, "Simulating a recipient that fails to initialize"));

    auto coordinator = initializeAndGetCoordinator();
    auto completionStatus = coordinator->getCompletionFuture().getNoThrow();
    ASSERT_EQ(completionStatus, ErrorCodes::InternalError) << completionStatus;
    ASSERT_STRING_CONTAINS(completionStatus.reason(), "Simulating a recipient that fails");

    assertAbortedOnAllParticipantsAndCleanedUp(opCtx);
}

// A coordinator that fails over again while aborting after the failure of its causality barrier
// resumes the abort, reports the original error and sends no Initialize command.
TEST_F(ReshardingCoordinatorServiceTest, FailoverWhileAbortingAfterFailureOnRecoveryResumesAbort) {
    auto opCtx = operationContext();
    auto coordinator = recoverCoordinatorPausedInInitialization();
    externalState()->pushCausalityBarrierError(ErrorCodes::InternalError);
    auto instanceId =
        BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName << _reshardingUUID);

    failInitializeCommandsOnAllParticipants();

    // Keep the abort from completing by making it fail with a retryable error on a participant.
    rpcRunner()->failCommandOnShard(
        ShardsvrAbortReshardCollection::kCommandName,
        makeDefaultReshardingOptions().recipientShardIds.back(),
        Status(ErrorCodes::HostUnreachable, "Simulating an unreachable shard"));
    globalFailPointRegistry().find("pauseAfterInsertCoordinatorDoc")->setMode(FailPoint::off, 0);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kAborting);

    stepDown(opCtx);
    const auto deposedCoordinatorStatus = coordinator->getCompletionFuture().getNoThrow();
    ASSERT_EQ(deposedCoordinatorStatus, ErrorCodes::CallbackCanceled) << deposedCoordinatorStatus;
    coordinator.reset();

    auto coordinatorDoc = getCoordinatorDoc(opCtx);
    ASSERT_EQ(coordinatorDoc.getState(), CoordinatorStateEnum::kAborting);
    ASSERT(coordinatorDoc.getAbortReason());

    rpcRunner()->clearCommandFailures();

    stepUp(opCtx);
    coordinator = getCoordinator(opCtx, instanceId);

    auto completionStatus = coordinator->getCompletionFuture().getNoThrow();
    ASSERT_EQ(completionStatus, ErrorCodes::InternalError) << completionStatus;
    ASSERT_STRING_CONTAINS(completionStatus.reason(), "Simulating causality barrier failure");

    assertNoInitializeCommandSent();
    assertAbortedOnAllParticipantsAndCleanedUp(opCtx);
}

class ReshardingCoordinatorServiceFailCloningVerificationTest
    : public ReshardingCoordinatorServiceTestBase {
public:
    ExternalStateForTest::Options getExternalStateOptions() const override {
        return {.documentsToCopy = documentsToCopy,
                .documentsDelta = documentsDelta,
                .verifyClonedErrorCode = verifyClonedErrorCode};
    }

protected:
    const ErrorCodes::Error verifyClonedErrorCode{9858201};
};

TEST_F(ReshardingCoordinatorServiceFailCloningVerificationTest, AbortIfPerformVerification) {
    const std::vector<CoordinatorStateEnum> states = {CoordinatorStateEnum::kPreparingToDonate,
                                                      CoordinatorStateEnum::kCloning,
                                                      CoordinatorStateEnum::kAborting};

    PauseDuringStateTransitions stateTransitionsGuard{controller(), states};

    auto opCtx = operationContext();

    auto reshardingOptions = makeDefaultReshardingOptions();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   reshardingOptions);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);

    makeDonorsReadyToDonateWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCloning);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCloning);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);

    makeRecipientsFinishedCloningWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kAborting);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kAborting);

    ASSERT_THROWS_CODE(
        coordinator->getCompletionFuture().get(opCtx), DBException, verifyClonedErrorCode);
}

TEST_F(ReshardingCoordinatorServiceFailCloningVerificationTest, CommitIfNotPerformVerification) {
    auto reshardingOptions = makeDefaultReshardingOptions();
    reshardingOptions.performVerification = false;

    runReshardingToCompletion(TransitionFunctionMap{},
                              /*stateTransitionsGuard=*/nullptr,
                              {CoordinatorStateEnum::kPreparingToDonate,
                               CoordinatorStateEnum::kCloning,
                               CoordinatorStateEnum::kApplying,
                               CoordinatorStateEnum::kBlockingWrites,
                               CoordinatorStateEnum::kCommitting},
                              reshardingOptions);
}

class ReshardingCoordinatorServiceFailFinalVerificationTest
    : public ReshardingCoordinatorServiceTestBase {
public:
    ExternalStateForTest::Options getExternalStateOptions() const override {
        return {.documentsToCopy = documentsToCopy,
                .documentsDelta = documentsDelta,
                .verifyFinalErrorCode = verifyFinalErrorCode};
    }

protected:
    const ErrorCodes::Error verifyFinalErrorCode{9858601};
};

TEST_F(ReshardingCoordinatorServiceFailFinalVerificationTest, AbortIfPerformVerification) {
    const std::vector<CoordinatorStateEnum> states = {CoordinatorStateEnum::kPreparingToDonate,
                                                      CoordinatorStateEnum::kCloning,
                                                      CoordinatorStateEnum::kBlockingWrites,
                                                      CoordinatorStateEnum::kAborting};

    PauseDuringStateTransitions stateTransitionsGuard{controller(), states};

    auto opCtx = operationContext();

    auto reshardingOptions = makeDefaultReshardingOptions();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   reshardingOptions);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);

    makeDonorsReadyToDonateWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCloning);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCloning);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);

    makeRecipientsFinishedCloningWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kApplying);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kApplying);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);

    coordinator->onOkayToEnterCritical();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kBlockingWrites);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kBlockingWrites);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kBlockingWrites);

    makeRecipientsBeInStrictConsistencyWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kAborting);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kAborting);

    ASSERT_THROWS_CODE(
        coordinator->getCompletionFuture().get(opCtx), DBException, verifyFinalErrorCode);
}

class ReshardingCoordinatorServiceIncompleteDataVerificationTest
    : public ReshardingCoordinatorServiceTestBase {
public:
    ExternalStateForTest::Options getExternalStateOptions() const override {
        return {.documentsToCopy = documentsToCopy,
                .documentsDelta = documentsDelta,
                .verifyFinalErrorCode = ErrorCodes::ReshardingValidationIncompleteData};
    }
};

TEST_F(ReshardingCoordinatorServiceIncompleteDataVerificationTest,
       CommitIfIncompleteDataVerificationError) {
    auto reshardingOptions = makeDefaultReshardingOptions();

    runReshardingToCompletion(TransitionFunctionMap{},
                              /*stateTransitionsGuard=*/nullptr,
                              {CoordinatorStateEnum::kPreparingToDonate,
                               CoordinatorStateEnum::kCloning,
                               CoordinatorStateEnum::kApplying,
                               CoordinatorStateEnum::kBlockingWrites,
                               CoordinatorStateEnum::kCommitting},
                              reshardingOptions);
}

TEST_F(ReshardingCoordinatorServiceFailFinalVerificationTest, CommitIfNotPerformVerification) {
    auto reshardingOptions = makeDefaultReshardingOptions();
    reshardingOptions.performVerification = false;

    runReshardingToCompletion(TransitionFunctionMap{},
                              /*stateTransitionsGuard=*/nullptr,
                              {CoordinatorStateEnum::kPreparingToDonate,
                               CoordinatorStateEnum::kCloning,
                               CoordinatorStateEnum::kApplying,
                               CoordinatorStateEnum::kBlockingWrites,
                               CoordinatorStateEnum::kCommitting},
                              reshardingOptions);
}

TEST_F(ReshardingCoordinatorServiceTest, FailedCommittingValidationAbortsOperation) {
    const std::vector<CoordinatorStateEnum> states = {CoordinatorStateEnum::kPreparingToDonate,
                                                      CoordinatorStateEnum::kCloning,
                                                      CoordinatorStateEnum::kApplying,
                                                      CoordinatorStateEnum::kBlockingWrites,
                                                      CoordinatorStateEnum::kAborting};

    PauseDuringStateTransitions stateTransitionsGuard{controller(), states};

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   makeDefaultReshardingOptions());

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);

    makeDonorsReadyToDonateWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCloning);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCloning);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);

    makeRecipientsFinishedCloningWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kApplying);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kApplying);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);

    coordinator->onOkayToEnterCritical();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kBlockingWrites);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kBlockingWrites);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kBlockingWrites);

    FailPointEnableBlock failpoint("reshardingCoordinatorCorruptDocBeforeValidation",
                                   FailPoint::ModeOptions{.mode = FailPoint::nTimes,
                                                          .val = 1,
                                                          .extra = BSON("state" << "committing")});
    unittest::TassertGuard tassertGuard(1);

    makeRecipientsBeInStrictConsistencyWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kAborting);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kAborting);

    ASSERT_THROWS_CODE(coordinator->getCompletionFuture().get(opCtx),
                       DBException,
                       ErrorCodes::ReshardingPreconditionFailure);
}

TEST_F(ReshardingCoordinatorServiceTest, ParticipantAbortBeforeDecisionWriteAbortsOperation) {
    const std::vector<CoordinatorStateEnum> states = {CoordinatorStateEnum::kPreparingToDonate,
                                                      CoordinatorStateEnum::kCloning,
                                                      CoordinatorStateEnum::kApplying,
                                                      CoordinatorStateEnum::kBlockingWrites,
                                                      CoordinatorStateEnum::kAborting};

    PauseDuringStateTransitions stateTransitionsGuard{controller(), states};

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   makeDefaultReshardingOptions());

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);

    makeDonorsReadyToDonateWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCloning);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCloning);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);

    makeRecipientsFinishedCloningWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kApplying);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kApplying);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);

    coordinator->onOkayToEnterCritical();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kBlockingWrites);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kBlockingWrites);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kBlockingWrites);

    unittest::TassertGuard tassertGuard(1);

    {
        FailPointEnableBlock pauseBeforeDecision(
            "reshardingPauseCoordinatorBeforeDecisionPersisted");

        makeRecipientsBeInStrictConsistencyWithAssert(opCtx);
        pauseBeforeDecision.wait(opCtx, 1);

        // Written after the strict-consistency snapshot was taken.
        Status abortReasonStatus{ErrorCodes::SnapshotUnavailable, "test simulated donor error"};
        BSONObjBuilder abortReasonBuilder;
        abortReasonStatus.serialize(&abortReasonBuilder);
        updateCoordinatorDoc(
            opCtx,
            _reshardingUUID,
            BSON("$set" << BSON(std::string(ReshardingCoordinatorDocument::kDonorShardsFieldName) +
                                    ".$[].mutableState.abortReason"
                                << abortReasonBuilder.obj())));
    }

    stateTransitionsGuard.wait(CoordinatorStateEnum::kAborting);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kAborting);

    ASSERT_THROWS_CODE(coordinator->getCompletionFuture().get(opCtx),
                       DBException,
                       ErrorCodes::ReshardingPreconditionFailure);
}

TEST_F(ReshardingCoordinatorServiceTest, FailedCloningValidationAbortsOperation) {
    const std::vector<CoordinatorStateEnum> states = {CoordinatorStateEnum::kPreparingToDonate,
                                                      CoordinatorStateEnum::kAborting};

    PauseDuringStateTransitions stateTransitionsGuard{controller(), states};

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   makeDefaultReshardingOptions());

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);

    FailPointEnableBlock failpoint("reshardingCoordinatorCorruptDocBeforeValidation",
                                   FailPoint::ModeOptions{.mode = FailPoint::nTimes,
                                                          .val = 1,
                                                          .extra = BSON("state" << "cloning")});
    unittest::TassertGuard tassertGuard(1);

    makeDonorsReadyToDonateWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kAborting);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kAborting);

    ASSERT_THROWS_CODE(coordinator->getCompletionFuture().get(opCtx),
                       DBException,
                       ErrorCodes::ReshardingPreconditionFailure);
    // The cloning transaction aborted, so recipients were never told to clone.
    ASSERT_EQ(rpcRunner()->getRecipientCloneCommandCount(), 0);
}

TEST_F(ReshardingCoordinatorServiceTest, FailedCloningPostValidationAbortsOperation) {
    const std::vector<CoordinatorStateEnum> states = {CoordinatorStateEnum::kPreparingToDonate,
                                                      CoordinatorStateEnum::kAborting};

    PauseDuringStateTransitions stateTransitionsGuard{controller(), states};

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   makeDefaultReshardingOptions());

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);

    FailPointEnableBlock failpoint(
        "reshardingCoordinatorCorruptDocBeforeValidation",
        FailPoint::ModeOptions{.mode = FailPoint::nTimes,
                               .val = 1,
                               .extra = BSON("state" << "cloning"
                                                     << "post" << true)});
    unittest::TassertGuard tassertGuard(1);

    makeDonorsReadyToDonateWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kAborting);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kAborting);

    ASSERT_THROWS_CODE(coordinator->getCompletionFuture().get(opCtx),
                       DBException,
                       ErrorCodes::ReshardingPostconditionFailure);
    // The post check threw before the coordinator told recipients to clone.
    ASSERT_EQ(rpcRunner()->getRecipientCloneCommandCount(), 0);
}

TEST_F(ReshardingCoordinatorServiceTest, FailedInitializingPostValidationCountsFailure) {
    FailPointEnableBlock failpoint(
        "reshardingCoordinatorCorruptDocBeforeValidation",
        FailPoint::ModeOptions{.mode = FailPoint::nTimes,
                               .val = 1,
                               .extra = BSON("state" << "initializing"
                                                     << "post" << true)});
    unittest::TassertGuard tassertGuard(1);

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator();

    ASSERT_THROWS_CODE(coordinator->getCompletionFuture().get(opCtx),
                       DBException,
                       ErrorCodes::ReshardingPostconditionFailure);

    BSONObjBuilder bob;
    ReshardingCumulativeMetrics::getForResharding(opCtx->getServiceContext())
        ->reportForServerStatus(&bob);
    auto cumulativeMetricsBSON = bob.obj();
    ASSERT_EQ(cumulativeMetricsBSON["resharding"]["countStarted"].numberInt(), 1);
    ASSERT_EQ(cumulativeMetricsBSON["resharding"]["countFailed"].numberInt(), 1);
}

TEST_F(ReshardingCoordinatorServiceTest, FailedCommittingPostValidationDoesNotStopCommit) {
    PauseDuringStateTransitions stateTransitionsGuard{
        controller(), {CoordinatorStateEnum::kBlockingWrites, CoordinatorStateEnum::kCommitting}};

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator();

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
    makeDonorsReadyToDonateWithAssert(opCtx);

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);
    makeRecipientsFinishedCloningWithAssert(opCtx);

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);
    coordinator->onOkayToEnterCritical();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kBlockingWrites);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kBlockingWrites);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kBlockingWrites);

    // The decision is durable by the time the post check runs, so the tripwire must not throw.
    FailPointEnableBlock failpoint(
        "reshardingCoordinatorCorruptDocBeforeValidation",
        FailPoint::ModeOptions{.mode = FailPoint::nTimes,
                               .val = 1,
                               .extra = BSON("state" << "committing"
                                                     << "post" << true)});
    unittest::TassertGuard tassertGuard(1);

    makeRecipientsBeInStrictConsistencyWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCommitting);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCommitting);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCommitting);

    makeDonorsProceedToDoneWithAssert(opCtx);
    makeRecipientsProceedToDoneWithAssert(opCtx);

    ASSERT_OK(coordinator->getCompletionFuture().getNoThrow());
}

TEST_F(ReshardingCoordinatorServiceTest, FailedBlockingWritesPostValidationAbortsOperation) {
    PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                      CoordinatorStateEnum::kAborting};

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator();

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
    makeDonorsReadyToDonateWithAssert(opCtx);

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);
    makeRecipientsFinishedCloningWithAssert(opCtx);

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);

    FailPointEnableBlock failpoint(
        "reshardingCoordinatorCorruptDocBeforeValidation",
        FailPoint::ModeOptions{.mode = FailPoint::nTimes,
                               .val = 1,
                               .extra = BSON("state" << "blocking-writes"
                                                     << "post" << true)});
    unittest::TassertGuard tassertGuard(1);

    coordinator->onOkayToEnterCritical();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kAborting);
    ASSERT_FALSE(getCollectionCatalogEntry(opCtx).getAllowChunkOperations());
    stateTransitionsGuard.unset(CoordinatorStateEnum::kAborting);

    ASSERT_THROWS_CODE(coordinator->getCompletionFuture().get(opCtx),
                       DBException,
                       ErrorCodes::ReshardingPostconditionFailure);
    ASSERT_GT(rpcRunner()->getAbortCommandCount(), 0);
    checkCoordinatorDocumentRemoved(opCtx);
    ASSERT_TRUE(getCollectionCatalogEntry(opCtx).getAllowChunkOperations());
    DBDirectClient client(opCtx);
    ASSERT_BSONOBJ_EQ(client.findOne(NamespaceString::kConfigsvrCollectionsNamespace,
                                     BSON(CollectionType::kNssFieldName << _tempNss.ns_forTest())),
                      BSONObj());
}

TEST_F(ReshardingCoordinatorServiceTest, FailedPostCheckCatalogReadSkipsValidation) {
    auto opCtx = operationContext();
    unittest::LogCaptureGuard logs;
    // InternalError is not retried, so the operation would abort if the error escaped.
    auto coordinator = startAndFailCloningPostCheckCatalogRead(opCtx, ErrorCodes::InternalError);

    runFromCloningToCompletion(opCtx, coordinator);
    logs.stop();
    ASSERT_EQ(logs.countBSONContainingSubset(BSON("id" << 13840100)), 1);
}

TEST_F(ReshardingCoordinatorServiceTest, FailedAbortingValidationDoesNotBlockCleanup) {
    const std::vector<CoordinatorStateEnum> states = {CoordinatorStateEnum::kPreparingToDonate,
                                                      CoordinatorStateEnum::kCloning};

    PauseDuringStateTransitions stateTransitionsGuard{controller(), states};

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);

    makeDonorsReadyToDonateWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCloning);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCloning);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);

    FailPointEnableBlock failpoint("reshardingCoordinatorCorruptDocBeforeValidation",
                                   FailPoint::ModeOptions{.mode = FailPoint::nTimes,
                                                          .val = 1,
                                                          .extra = BSON("state" << "aborting")});
    unittest::TassertGuard tassertGuard(1);

    makeRecipientsReturnErrorWithAssert(opCtx);

    // The tripwire on the aborting edge must not replace the original abort error or stop cleanup.
    ASSERT_THROWS_CODE(coordinator->getCompletionFuture().get(opCtx),
                       DBException,
                       ErrorCodes::SnapshotUnavailable);
}

TEST_F(ReshardingCoordinatorServiceTest,
       CoordinatorDocDonorShardEntriesShouldHaveDocumentsToCopyAndFinal) {
    auto reshardingOptions = makeDefaultReshardingOptions();
    auto checkPersistentStates = [&] {
        auto opCtx = operationContext();
        auto coordinatorDoc = getCoordinatorDoc(opCtx);
        checkDonorDocumentsToCopyMetrics(coordinatorDoc);
        checkDonorDocumentsFinalMetrics(coordinatorDoc);
    };

    auto transitionFunctions =
        TransitionFunctionMap{{CoordinatorStateEnum::kCloning, checkPersistentStates},
                              {CoordinatorStateEnum::kApplying, checkPersistentStates},
                              {CoordinatorStateEnum::kBlockingWrites, checkPersistentStates},
                              {CoordinatorStateEnum::kCommitting, checkPersistentStates}};
    auto states = {CoordinatorStateEnum::kPreparingToDonate,
                   CoordinatorStateEnum::kCloning,
                   CoordinatorStateEnum::kApplying,
                   CoordinatorStateEnum::kBlockingWrites,
                   CoordinatorStateEnum::kCommitting};
    runReshardingToCompletion(
        transitionFunctions, /*stateTransitionsGuard=*/nullptr, states, reshardingOptions);
}

TEST_F(ReshardingCoordinatorServiceTest, DeltaCollectorErrorDuringBlockingWritesSkipsVerification) {
    // The delta collector runs asynchronously after the coordinator enters kBlockingWrites. Its
    // error is only surfaced when _verifyFinalCollection awaits the delta future, which happens
    // after all recipients reach strict consistency. We must drive recipients to strict
    // consistency so the coordinator calls _verifyFinalCollection and observes the error.
    //
    // An error from a participant's change-streams monitor must not abort the resharding operation
    // as verfication is best effort.
    PauseDuringStateTransitions stateTransitionsGuard{
        controller(), {CoordinatorStateEnum::kBlockingWrites, CoordinatorStateEnum::kCommitting}};

    externalState()->throwUnrecoverableErrorIn(CoordinatorStateEnum::kBlockingWrites,
                                               kGetDocumentsDeltaFromDonors);

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator();

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
    makeDonorsReadyToDonateWithAssert(opCtx);

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);
    makeRecipientsFinishedCloningWithAssert(opCtx);

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);
    coordinator->onOkayToEnterCritical();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kBlockingWrites);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kBlockingWrites);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kBlockingWrites);
    makeRecipientsBeInStrictConsistencyWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCommitting);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCommitting);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCommitting);

    makeDonorsProceedToDoneWithAssert(opCtx);
    makeRecipientsProceedToDoneWithAssert(opCtx);

    ASSERT_OK(coordinator->getCompletionFuture().getNoThrow());
}

class ReshardingCoordinatorServiceFailGetDocumentsToCopy
    : public ReshardingCoordinatorServiceTestBase {
public:
    ExternalStateForTest::Options getExternalStateOptions() const override {
        return {.documentsToCopy = documentsToCopy,
                .documentsDelta = documentsDelta,
                .getDocumentsToCopyErrorCode = getDocumentsToCopyErrorCode};
    }

protected:
    const ErrorCodes::Error getDocumentsToCopyErrorCode{9858108};
};

TEST_F(ReshardingCoordinatorServiceFailGetDocumentsToCopy,
       SilentlyIgnoreErrorsIfPerformVerification) {
    // Fetch errors are silently swallowed: the coordinator should skip cloned-collection
    // verification and continue to kApplying rather than aborting.
    auto opCtx = operationContext();

    auto reshardingOptions = makeDefaultReshardingOptions();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   reshardingOptions);

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
    makeDonorsReadyToDonateWithAssert(opCtx);

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);
    makeRecipientsFinishedCloningWithAssert(opCtx);

    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);

    // Verification was skipped because the fetch failed.
    ASSERT_EQ(externalState()->getVerifyClonedCollectionCallCount(), 0);

    stepDown(opCtx);
    ASSERT_EQ(coordinator->getCompletionFuture().getNoThrow(), ErrorCodes::CallbackCanceled);
}

TEST_F(
    ReshardingCoordinatorServiceFailGetDocumentsToCopy,
    CoordinatorDocDonorShardEntriesShouldNotHaveDocumentsToCopyAndFinalIfNotPerformVerification) {
    auto reshardingOptions = makeDefaultReshardingOptions();
    reshardingOptions.performVerification = false;
    auto checkPersistentStates = [&] {
        auto opCtx = operationContext();
        auto coordinatorDoc = getCoordinatorDoc(opCtx);
        checkDonorDocumentsToCopyMetrics(coordinatorDoc);
        checkDonorDocumentsFinalMetrics(coordinatorDoc);
    };

    auto transitionFunctions =
        TransitionFunctionMap{{CoordinatorStateEnum::kCloning, checkPersistentStates},
                              {CoordinatorStateEnum::kApplying, checkPersistentStates},
                              {CoordinatorStateEnum::kBlockingWrites, checkPersistentStates},
                              {CoordinatorStateEnum::kCommitting, checkPersistentStates}};
    auto states = {CoordinatorStateEnum::kPreparingToDonate,
                   CoordinatorStateEnum::kCloning,
                   CoordinatorStateEnum::kApplying,
                   CoordinatorStateEnum::kBlockingWrites,
                   CoordinatorStateEnum::kCommitting};
    runReshardingToCompletion(
        transitionFunctions, /*stateTransitionsGuard=*/nullptr, states, reshardingOptions);
}

class ReshardingCoordinatorServiceReturnZeroFromGetDocumentsToCopy
    : public ReshardingCoordinatorServiceTestBase {
public:
    ExternalStateForTest::Options getExternalStateOptions() const override {
        return {.documentsToCopy = documentsToCopy, .documentsDelta = documentsDelta};
    }

protected:
    const std::map<ShardId, int64_t> documentsToCopy = {
        {shardId0, 0},
        {shardId1, 0},
    };
};

TEST_F(ReshardingCoordinatorServiceReturnZeroFromGetDocumentsToCopy,
       CoordinatorDocDonorShardEntriesShouldHaveDocumentsToCopyEvenWithZeroDocuments) {
    auto reshardingOptions = makeDefaultReshardingOptions();
    auto checkPersistentStates = [&] {
        auto opCtx = operationContext();
        auto coordinatorDoc = getCoordinatorDoc(opCtx);
        if (coordinatorDoc.getState() >= CoordinatorStateEnum::kApplying) {
            for (const auto& donorShardEntry : coordinatorDoc.getDonorShards()) {
                ASSERT_TRUE(donorShardEntry.getDocumentsToCopy().has_value());
                ASSERT_EQUALS(*donorShardEntry.getDocumentsToCopy(), (int64_t)0);
            }
        }
    };

    auto transitionFunctions =
        TransitionFunctionMap{{CoordinatorStateEnum::kCloning, checkPersistentStates},
                              {CoordinatorStateEnum::kApplying, checkPersistentStates},
                              {CoordinatorStateEnum::kBlockingWrites, checkPersistentStates},
                              {CoordinatorStateEnum::kCommitting, checkPersistentStates}};
    auto states = {CoordinatorStateEnum::kPreparingToDonate,
                   CoordinatorStateEnum::kCloning,
                   CoordinatorStateEnum::kApplying,
                   CoordinatorStateEnum::kBlockingWrites,
                   CoordinatorStateEnum::kCommitting};
    runReshardingToCompletion(
        transitionFunctions, /*stateTransitionsGuard=*/nullptr, states, reshardingOptions);
}

class ReshardingCoordinatorServiceFailGetDocumentsDelta
    : public ReshardingCoordinatorServiceTestBase {
public:
    ExternalStateForTest::Options getExternalStateOptions() const override {
        return {.documentsToCopy = documentsToCopy,
                .documentsDelta = documentsDelta,
                .getDocumentsDeltaErrorCode = getDocumentsDeltaErrorCode};
    }

protected:
    const ErrorCodes::Error getDocumentsDeltaErrorCode{9858608};
};

TEST_F(ReshardingCoordinatorServiceFailGetDocumentsDelta, ContinuesIfPerformVerification) {
    // A failure to fetch the document count delta from a participant's change streams monitor must
    // not abort the resharding operation as verfication is best effort.
    const std::vector<CoordinatorStateEnum> states = {CoordinatorStateEnum::kPreparingToDonate,
                                                      CoordinatorStateEnum::kCloning,
                                                      CoordinatorStateEnum::kApplying,
                                                      CoordinatorStateEnum::kBlockingWrites,
                                                      CoordinatorStateEnum::kCommitting};

    PauseDuringStateTransitions stateTransitionsGuard{controller(), states};

    auto opCtx = operationContext();

    auto reshardingOptions = makeDefaultReshardingOptions();
    auto coordinator = initializeAndGetCoordinator(_reshardingUUID,
                                                   _originalNss,
                                                   _tempNss,
                                                   _newShardKey,
                                                   _originalUUID,
                                                   _oldShardKey,
                                                   reshardingOptions);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);

    makeDonorsReadyToDonateWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCloning);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCloning);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);

    makeRecipientsFinishedCloningWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kApplying);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kApplying);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);

    coordinator->onOkayToEnterCritical();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kBlockingWrites);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kBlockingWrites);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kBlockingWrites);

    makeRecipientsBeInStrictConsistencyWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCommitting);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCommitting);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCommitting);

    makeDonorsProceedToDoneWithAssert(opCtx);
    makeRecipientsProceedToDoneWithAssert(opCtx);

    ASSERT_OK(coordinator->getCompletionFuture().getNoThrow());
}

TEST_F(ReshardingCoordinatorServiceFailGetDocumentsDelta,
       CoordinatorDocDonorShardEntriesShouldNotHaveDocumentsFinalIfNotPerformVerification) {
    auto reshardingOptions = makeDefaultReshardingOptions();
    reshardingOptions.performVerification = false;
    auto checkPersistentStates = [&] {
        auto opCtx = operationContext();
        auto coordinatorDoc = getCoordinatorDoc(opCtx);
        checkDonorDocumentsFinalMetrics(coordinatorDoc);
    };

    auto transitionFunctions =
        TransitionFunctionMap{{CoordinatorStateEnum::kCloning, checkPersistentStates},
                              {CoordinatorStateEnum::kApplying, checkPersistentStates},
                              {CoordinatorStateEnum::kBlockingWrites, checkPersistentStates},
                              {CoordinatorStateEnum::kCommitting, checkPersistentStates}};
    auto states = {CoordinatorStateEnum::kPreparingToDonate,
                   CoordinatorStateEnum::kCloning,
                   CoordinatorStateEnum::kApplying,
                   CoordinatorStateEnum::kBlockingWrites,
                   CoordinatorStateEnum::kCommitting};
    runReshardingToCompletion(
        transitionFunctions, /*stateTransitionsGuard=*/nullptr, states, reshardingOptions);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithoutQuiescingBeforeFailover_AbortWithQuiescingAfterFailover_PreparingToDonate) {
    runReshardingAbortWithoutQuiescingBeforeFailover(CoordinatorStateEnum::kPreparingToDonate,
                                                     resharding::AbortType::kAbortWithQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithoutQuiescingBeforeFailover_AbortWithoutQuiescingAfterFailover_PreparingToDonate) {
    runReshardingAbortWithoutQuiescingBeforeFailover(CoordinatorStateEnum::kPreparingToDonate,
                                                     resharding::AbortType::kAbortSkipQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithQuiescingBeforeFailover_AbortWithQuiescingAfterFailover_PreparingToDonate) {
    runReshardingAbortWithQuiescingBeforeFailover(CoordinatorStateEnum::kPreparingToDonate,
                                                  resharding::AbortType::kAbortWithQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithQuiescingBeforeFailover_AbortWithoutQuiescingAfterFailover_PreparingToDonate) {
    runReshardingAbortWithQuiescingBeforeFailover(CoordinatorStateEnum::kPreparingToDonate,
                                                  resharding::AbortType::kAbortSkipQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithoutQuiescingBeforeFailover_AbortWithQuiescingAfterFailover_Cloning) {
    runReshardingAbortWithoutQuiescingBeforeFailover(CoordinatorStateEnum::kCloning,
                                                     resharding::AbortType::kAbortWithQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithoutQuiescingBeforeFailover_AbortWithoutQuiescingAfterFailover_Cloning) {
    runReshardingAbortWithoutQuiescingBeforeFailover(CoordinatorStateEnum::kCloning,
                                                     resharding::AbortType::kAbortSkipQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithQuiescingBeforeFailover_AbortWithQuiescingAfterFailover_Cloning) {
    runReshardingAbortWithQuiescingBeforeFailover(CoordinatorStateEnum::kCloning,
                                                  resharding::AbortType::kAbortWithQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithQuiescingBeforeFailover_AbortWithoutQuiescingAfterFailover_Cloning) {
    runReshardingAbortWithQuiescingBeforeFailover(CoordinatorStateEnum::kCloning,
                                                  resharding::AbortType::kAbortSkipQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithoutQuiescingBeforeFailover_AbortWithQuiescingAfterFailover_Applying) {
    runReshardingAbortWithoutQuiescingBeforeFailover(CoordinatorStateEnum::kApplying,
                                                     resharding::AbortType::kAbortWithQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithoutQuiescingBeforeFailover_AbortWithoutQuiescingAfterFailover_Applying) {
    runReshardingAbortWithoutQuiescingBeforeFailover(CoordinatorStateEnum::kApplying,
                                                     resharding::AbortType::kAbortSkipQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithQuiescingBeforeFailover_AbortWithQuiescingAfterFailover_Applying) {
    runReshardingAbortWithQuiescingBeforeFailover(CoordinatorStateEnum::kApplying,
                                                  resharding::AbortType::kAbortWithQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithQuiescingBeforeFailover_AbortWithoutQuiescingAfterFailover_Applying) {
    runReshardingAbortWithQuiescingBeforeFailover(CoordinatorStateEnum::kApplying,
                                                  resharding::AbortType::kAbortSkipQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithoutQuiescingBeforeFailover_AbortWithQuiescingAfterFailover_BlockingWrites) {
    runReshardingAbortWithoutQuiescingBeforeFailover(CoordinatorStateEnum::kBlockingWrites,
                                                     resharding::AbortType::kAbortWithQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithoutQuiescingBeforeFailover_AbortWithoutQuiescingAfterFailover_BlockingWrites) {
    runReshardingAbortWithoutQuiescingBeforeFailover(CoordinatorStateEnum::kBlockingWrites,
                                                     resharding::AbortType::kAbortSkipQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithQuiescingBeforeFailover_AbortWithQuiescingAfterFailover_BlockingWrites) {
    runReshardingAbortWithQuiescingBeforeFailover(CoordinatorStateEnum::kBlockingWrites,
                                                  resharding::AbortType::kAbortWithQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest,
       AbortWithQuiescingBeforeFailover_AbortWithoutQuiescingAfterFailover_BlockingWrites) {
    runReshardingAbortWithQuiescingBeforeFailover(CoordinatorStateEnum::kBlockingWrites,
                                                  resharding::AbortType::kAbortSkipQuiesce);
}

TEST_F(ReshardingCoordinatorServiceTest, AbortDuringCommitDoesNotCauseInfiniteRetryLoop) {
    const std::vector<CoordinatorStateEnum> states = {CoordinatorStateEnum::kPreparingToDonate,
                                                      CoordinatorStateEnum::kCloning,
                                                      CoordinatorStateEnum::kApplying,
                                                      CoordinatorStateEnum::kBlockingWrites,
                                                      CoordinatorStateEnum::kCommitting};

    PauseDuringStateTransitions stateTransitionsGuard{controller(), states};

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
    makeDonorsReadyToDonateWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCloning);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCloning);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);
    makeRecipientsFinishedCloningWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kApplying);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kApplying);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);
    coordinator->onOkayToEnterCritical();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kBlockingWrites);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kBlockingWrites);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kBlockingWrites);
    makeRecipientsBeInStrictConsistencyWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCommitting);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCommitting);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCommitting);

    // Call abort after the coordinator has entered the committing state.
    // This should be ignored because the resharding operation is past the point of no return.
    coordinator->abort({resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});

    makeDonorsProceedToDoneWithAssert(opCtx);
    makeRecipientsProceedToDoneWithAssert(opCtx);

    ASSERT_OK(coordinator->getCompletionFuture().getNoThrow());
}

TEST_F(ReshardingCoordinatorServiceTest, TransientErrorAfterCoordinatorDocRemovedDoesNotFassert) {
    const std::vector<CoordinatorStateEnum> states = {CoordinatorStateEnum::kPreparingToDonate,
                                                      CoordinatorStateEnum::kCloning,
                                                      CoordinatorStateEnum::kApplying,
                                                      CoordinatorStateEnum::kBlockingWrites,
                                                      CoordinatorStateEnum::kCommitting};

    PauseDuringStateTransitions stateTransitionsGuard{controller(), states};

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);
    makeDonorsReadyToDonateWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCloning);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCloning);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCloning);
    makeRecipientsFinishedCloningWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kApplying);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kApplying);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kApplying);
    coordinator->onOkayToEnterCritical();

    stateTransitionsGuard.wait(CoordinatorStateEnum::kBlockingWrites);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kBlockingWrites);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kBlockingWrites);
    makeRecipientsBeInStrictConsistencyWithAssert(opCtx);

    stateTransitionsGuard.wait(CoordinatorStateEnum::kCommitting);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kCommitting);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kCommitting);

    auto pauseBeforeRemovingDoc =
        globalFailPointRegistry().find("reshardingPauseCoordinatorBeforeRemovingStateDoc");
    auto timesEntered = pauseBeforeRemovingDoc->setMode(FailPoint::alwaysOn, 0);

    makeDonorsProceedToDoneWithAssert(opCtx);
    makeRecipientsProceedToDoneWithAssert(opCtx);

    // Wait for the coordinator to reach the pause point (it has finished awaiting participants
    // and is about to remove the coordinator doc).
    pauseBeforeRemovingDoc->waitForTimesEntered(timesEntered + 1);

    // Arm the WC failure failpoint so the next transaction (the one that removes the coordinator
    // document) will commit successfully but report a transient error. This causes
    // WithAutomaticRetry to retry the entire post-commit block.
    globalFailPointRegistry()
        .find("shardingCatalogManagerWithTransactionFailWCAfterCommit")
        ->setMode(FailPoint::nTimes, 1);

    // Unpause: the coordinator removes the doc, gets the transient error, retries, and the
    // idempotent check at the top of the retry block detects the doc is gone and short-circuits.
    pauseBeforeRemovingDoc->setMode(FailPoint::off, 0);

    // The coordinator must complete successfully.
    ASSERT_OK(coordinator->getCompletionFuture().getNoThrow());
}

TEST_F(ReshardingCoordinatorServiceTest, SkipsParticipantWaitOnAbort) {
    PauseDuringStateTransitions stateTransitionsGuard{controller(),
                                                      CoordinatorStateEnum::kPreparingToDonate};

    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator();

    // Wait until kPreparingToDonate is committed to ensure coordinator sends abort commands to
    // participants.
    stateTransitionsGuard.wait(CoordinatorStateEnum::kPreparingToDonate);
    stateTransitionsGuard.unset(CoordinatorStateEnum::kPreparingToDonate);
    waitUntilCommittedCoordinatorDocReach(opCtx, CoordinatorStateEnum::kPreparingToDonate);

    {
        auto coordDoc = getCoordinatorDoc(opCtx);
        for (const auto& donor : coordDoc.getDonorShards()) {
            ASSERT_EQ(donor.getMutableState().getState(), DonorStateEnum::kUnused);
        }
        for (const auto& recipient : coordDoc.getRecipientShards()) {
            ASSERT_EQ(recipient.getMutableState().getState(), RecipientStateEnum::kUnused);
        }
    }

    // Abort while all participants are still in kUnused, which previously would cause a hang on
    // abort. See SERVER-92857.
    coordinator->abort({resharding::kUserAbortReason, resharding::AbortType::kAbortSkipQuiesce});

    ASSERT_EQ(coordinator->getCompletionFuture().getNoThrow(),
              ErrorCodes::ReshardCollectionAborted);
}

// The search index check is best effort, so resharding must proceed even when the check fails with
// an error that is not retryable.
TEST_F(ReshardingCoordinatorServiceTest,
       ReshardingSucceedsWhenSearchIndexCheckThrowsUnrecoverableError) {
    externalState()->pushSearchIndexError(ErrorCodes::InternalError);
    runReshardingToCompletion();
}

TEST_F(ReshardingCoordinatorServiceTest,
       ReshardingSucceedsWhenSearchIndexCheckThrowsSearchIndexManagementHostUnreachable) {
    externalState()->pushSearchIndexError(ErrorCodes::SearchIndexManagementHostUnreachable);
    runReshardingToCompletion();
}

TEST_F(ReshardingCoordinatorServiceTest, ReshardingSucceedsAfterSearchIndexCheckRetryableError) {
    externalState()->pushSearchIndexError(ErrorCodes::HostUnreachable);
    runReshardingToCompletion();
}

TEST_F(ReshardingCoordinatorServiceTest, ReshardingFailsWithIllegalOperationWhenSearchIndexExists) {
    externalState()->pushSearchIndexResult(true);
    auto opCtx = operationContext();
    auto coordinator = initializeAndGetCoordinator();
    ASSERT_THROWS_CODE(
        coordinator->getCompletionFuture().get(opCtx), DBException, ErrorCodes::IllegalOperation);
}

void simulateFcvTransitionInProgress() {
    // Simulate an in-progress FCV downgrade by giving the in-memory FCV document a transition
    // phase.
    // TODO(SERVER-131381): Review/rework this logic to avoid relying on FCV internals
    FeatureCompatibilityVersionDocument fcvDoc;
    // (Generic FCV reference): This test simulates an in-progress FCV downgrade.
    fcvDoc.setVersion(multiversion::GenericFCV::kLastLTS);
    fcvDoc.setTargetVersion(multiversion::GenericFCV::kLastLTS);
    fcvDoc.setPreviousVersion(multiversion::GenericFCV::kLatest);
    fcvDoc.setPhase(SetFCVPhaseEnum::kStart);
    serverGlobalParams.mutableFCV.setVersionFromFCVDocument(fcvDoc);
}

void restoreStableFcv() {
    FeatureCompatibilityVersionDocument fcvDoc;
    // (Generic FCV reference): Required test only setup.
    fcvDoc.setVersion(multiversion::GenericFCV::kLatest);
    serverGlobalParams.mutableFCV.setVersionFromFCVDocument(fcvDoc);
}

TEST_F(ReshardingCoordinatorServiceTest, CreatingNewCoordinatorDuringFcvTransitionIsRejected) {
    simulateFcvTransitionInProgress();

    // A brand-new resharding operation reaches the create path and must be rejected while the
    // transition is in progress.
    ASSERT_THROWS_CODE(initializeAndGetCoordinator(), DBException, ErrorCodes::CommandNotSupported);
}

TEST_F(ReshardingCoordinatorServiceTest, ConflictingReshardingOpPrecedesFcvTransitionRejection) {
    auto stateTransitionsGuard = std::make_unique<PauseDuringStateTransitions>(
        controller(), defaultReshardingCompletionStates());
    auto coordinator = initializeAndGetCoordinator();

    simulateFcvTransitionInProgress();

    // An active resharding operation conflicts before the FCV transition check is reached.
    ASSERT_THROWS_WITH_CHECK(
        initializeAndGetCoordinator(
            UUID::gen(), _originalNss, _tempNss, _newShardKey, UUID::gen(), _oldShardKey),
        DBException,
        [&](const DBException& ex) {
            ASSERT_EQ(ex.code(),
                      ErrorCodes::ReshardingCoordinatorServiceConflictingOperationInProgress);
            ASSERT_EQ(ex.extraInfo<ReshardingCoordinatorServiceConflictingOperationInProgressInfo>()
                          ->getInstance(),
                      coordinator);
        });

    restoreStableFcv();
    runReshardingToCompletion(TransitionFunctionMap{}, std::move(stateTransitionsGuard));
}

TEST_F(ReshardingCoordinatorServiceTest, ConflictingReshardingOpIsRejected) {
    auto stateTransitionsGuard = std::make_unique<PauseDuringStateTransitions>(
        controller(), defaultReshardingCompletionStates());
    auto coordinator = initializeAndGetCoordinator();

    ASSERT_THROWS_WITH_CHECK(
        initializeAndGetCoordinator(
            UUID::gen(), _originalNss, _tempNss, _newShardKey, UUID::gen(), _oldShardKey),
        DBException,
        [&](const DBException& ex) {
            ASSERT_EQ(ex.code(),
                      ErrorCodes::ReshardingCoordinatorServiceConflictingOperationInProgress);
            ASSERT_EQ(ex.extraInfo<ReshardingCoordinatorServiceConflictingOperationInProgressInfo>()
                          ->getInstance(),
                      coordinator);
        });

    runReshardingToCompletion(TransitionFunctionMap{}, std::move(stateTransitionsGuard));
}

}  // namespace
}  // namespace mongo
