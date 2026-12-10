// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/s/resharding/resharding_donor_service.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/client/dbclient_cursor.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/global_catalog/ddl/sharding_recovery_service.h"
#include "mongo/db/global_catalog/sharding_catalog_client.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/op_observer/op_observer_noop.h"
#include "mongo/db/op_observer/op_observer_registry.h"
#include "mongo/db/persistent_task_store.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/repl/primary_only_service_test_fixture.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/repl/storage_interface_mock.h"
#include "mongo/db/s/resharding/local_resharding_operations_registry.h"
#include "mongo/db/s/resharding/resharding_change_event_o2_field_gen.h"
#include "mongo/db/s/resharding/resharding_data_copy_util.h"
#include "mongo/db/s/resharding/resharding_op_observer.h"
#include "mongo/db/s/resharding/resharding_service_test_helpers.h"
#include "mongo/db/s/resharding/resharding_test_util.h"
#include "mongo/db/s/resharding/resharding_util.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/stdx/thread.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/concurrency/notification.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <functional>
#include <initializer_list>
#include <mutex>
#include <ostream>
#include <string>
#include <utility>

#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest


namespace mongo {
namespace {

using DonorStateTransitionController =
    resharding_service_test_helpers::StateTransitionController<DonorStateEnum>;
using OpObserverForTest =
    resharding_service_test_helpers::StateTransitionControllerOpObserver<DonorStateEnum,
                                                                         ReshardingDonorDocument>;
using PauseDuringStateTransitions =
    resharding_service_test_helpers::PauseDuringStateTransitions<DonorStateEnum>;

const ShardId donorShardId{"myShardId"};

class ExternalStateForTestImpl {
public:
    enum class ExternalFunction {
        kRefreshCollectionPlacementInfo,
        kUpdateCoordinatorDocument,
        kAbortUnpreparedTransactionIfNecessary,
    };

    ShardId myShardId(ServiceContext* serviceContext) const {
        return donorShardId;
    }

    void waitForCollectionFlush(OperationContext* opCtx, const NamespaceString& nss) {}

    void updateCoordinatorDocument(OperationContext* opCtx,
                                   const BSONObj& query,
                                   const BSONObj& update) {
        _maybeThrowErrorForFunction(opCtx, ExternalFunction::kUpdateCoordinatorDocument);
    }

    void refreshCollectionPlacementInfo(OperationContext* opCtx, const NamespaceString& sourceNss) {
        _maybeThrowErrorForFunction(opCtx, ExternalFunction::kRefreshCollectionPlacementInfo);
    }

    std::unique_ptr<ShardingRecoveryService::BeforeReleasingCustomAction>
    getOnReleaseCriticalSectionCustomAction(bool mustClearMetadata) {
        return std::make_unique<ShardingRecoveryService::NoCustomAction>();
    }

    void abortUnpreparedTransactionIfNecessary(
        OperationContext* opCtx,
        const boost::optional<ForwardableOperationMetadata> forwardableMetadata) {
        _maybeThrowErrorForFunction(opCtx,
                                    ExternalFunction::kAbortUnpreparedTransactionIfNecessary);
    }

    void throwUnrecoverableErrorIn(DonorStateEnum phase, ExternalFunction func) {
        _errorFunction = std::make_tuple(phase, func);
    }

private:
    boost::optional<std::tuple<DonorStateEnum, ExternalFunction>> _errorFunction = boost::none;

    DonorStateEnum _getCurrentPhaseOnDisk(OperationContext* opCtx) {
        DBDirectClient client(opCtx);

        auto doc = client.findOne(NamespaceString::kDonorReshardingOperationsNamespace, BSONObj{});
        auto mutableState = doc.getObjectField("mutableState");
        return idl::deserialize<DonorStateEnum>(mutableState.getStringField("state"),
                                                IDLParserContext{"reshardingDonorServiceTest"});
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

class ExternalStateForTest : public ReshardingDonorService::DonorStateMachineExternalState {
public:
    ExternalStateForTest(std::shared_ptr<ExternalStateForTestImpl> impl =
                             std::make_shared<ExternalStateForTestImpl>())
        : _impl(impl) {}

    ShardId myShardId(ServiceContext* serviceContext) const override {
        return _impl->myShardId(serviceContext);
    }

    void waitForCollectionFlush(OperationContext* opCtx, const NamespaceString& nss) override {
        _impl->waitForCollectionFlush(opCtx, nss);
    }

    void updateCoordinatorDocument(OperationContext* opCtx,
                                   const BSONObj& query,
                                   const BSONObj& update) override {
        _impl->updateCoordinatorDocument(opCtx, query, update);
    }

    void refreshCollectionPlacementInfo(OperationContext* opCtx,
                                        const NamespaceString& sourceNss) override {

        _impl->refreshCollectionPlacementInfo(opCtx, sourceNss);
    }

    std::unique_ptr<ShardingRecoveryService::BeforeReleasingCustomAction>
    getOnReleaseCriticalSectionCustomAction(bool mustClearMetadata) override {
        return _impl->getOnReleaseCriticalSectionCustomAction(mustClearMetadata);
    }

    void abortUnpreparedTransactionIfNecessary(
        OperationContext* opCtx,
        const boost::optional<ForwardableOperationMetadata>& metadata) override {
        _impl->abortUnpreparedTransactionIfNecessary(opCtx, metadata);
    }

private:
    std::shared_ptr<ExternalStateForTestImpl> _impl;
};

// Once armed with 'nss', blocks the next thread that drops it after the drop commits, until
// 'resume' is set. Registered at setUp because observers cannot be added while others run.
class PauseAfterDropOpObserver : public OpObserverNoop {
public:
    NamespaceFilters getNamespaceFilters() const override {
        return {NamespaceFilter::kNone, NamespaceFilter::kNone};
    }

    void arm(const NamespaceString& nss) {
        std::lock_guard lk(_mutex);
        _nss = nss;
    }

    repl::OpTime onDropCollection(OperationContext* opCtx,
                                  const NamespaceString& collectionName,
                                  const UUID& uuid,
                                  std::uint64_t numRecords,
                                  bool markFromMigrate,
                                  bool isTimeseries) override {
        {
            std::lock_guard lk(_mutex);
            if (!_nss || *_nss != collectionName) {
                return {};
            }
            _nss.reset();
        }
        shard_role_details::getRecoveryUnit(opCtx)->onCommit(
            [this](OperationContext*, boost::optional<Timestamp>) {
                paused.set();
                resume.get();
            });
        return {};
    }

    Notification<void> paused;
    Notification<void> resume;

private:
    std::mutex _mutex;
    boost::optional<NamespaceString> _nss;
};

struct TestOptions {
    bool isAlsoRecipient;
    bool performVerification = true;

    BSONObj toBSON() const {
        BSONObjBuilder bob;
        bob.append("isAlsoRecipient", isAlsoRecipient);
        bob.append("performVerification", performVerification);
        return bob.obj();
    }
};

std::vector<TestOptions> makeAllTestOptions() {
    std::vector<TestOptions> testOptions;
    for (bool isAlsoRecipient : {false, true}) {
        for (bool performVerification : {false, true}) {
            testOptions.push_back({isAlsoRecipient, performVerification});
        }
    }
    return testOptions;
}

class ReshardingDonorServiceForTest : public ReshardingDonorService {
public:
    explicit ReshardingDonorServiceForTest(
        ServiceContext* serviceContext,
        std::shared_ptr<ExternalStateForTestImpl> externalStateImpl =
            std::make_shared<ExternalStateForTestImpl>())
        : ReshardingDonorService(serviceContext),
          _serviceContext(serviceContext),
          _externalStateImpl(externalStateImpl) {}

    std::shared_ptr<PrimaryOnlyService::Instance> constructInstance(BSONObj initialState) override {
        return std::make_shared<DonorStateMachine>(
            this,
            ReshardingDonorDocument::parse(initialState,
                                           IDLParserContext{"ReshardingDonorServiceForTest"}),
            std::make_unique<ExternalStateForTest>(_externalStateImpl),
            _serviceContext);
    }

private:
    ServiceContext* _serviceContext;
    std::shared_ptr<ExternalStateForTestImpl> _externalStateImpl;
};

class ReshardingDonorServiceTest : public repl::PrimaryOnlyServiceMongoDTest {
public:
    using DonorStateMachine = ReshardingDonorService::DonorStateMachine;
    using enum ExternalStateForTestImpl::ExternalFunction;

    std::unique_ptr<repl::PrimaryOnlyService> makeService(ServiceContext* serviceContext) override {
        return std::make_unique<ReshardingDonorServiceForTest>(serviceContext, _externalStateImpl);
    }

    void setUp() override {
        _externalStateImpl = std::make_shared<ExternalStateForTestImpl>();
        repl::PrimaryOnlyServiceMongoDTest::setUp();

        auto serviceContext = getServiceContext();
        auto storageMock = std::make_unique<repl::StorageInterfaceMock>();
        repl::StorageInterface::set(serviceContext, std::move(storageMock));

        // Maintains LocalReshardingOperationsRegistry from the donor document writes.
        _opObserverRegistry->addObserver(std::make_unique<ReshardingOpObserver>());
        _controller = std::make_shared<DonorStateTransitionController>();
        _opObserverRegistry->addObserver(std::make_unique<OpObserverForTest>(
            _controller,
            NamespaceString::kDonorReshardingOperationsNamespace,
            [](const ReshardingDonorDocument& donorDoc) {
                return donorDoc.getMutableState().getState();
            }));
        auto pauseAfterDrop = std::make_unique<PauseAfterDropOpObserver>();
        _pauseAfterDrop = pauseAfterDrop.get();
        _opObserverRegistry->addObserver(std::move(pauseAfterDrop));
    }

    DonorStateTransitionController* controller() {
        return _controller.get();
    }

    ExternalStateForTestImpl* externalState() {
        return _externalStateImpl.get();
    }

    ReshardingDonorDocument makeStateDocument(const TestOptions& testOptions) {
        DonorShardContext donorCtx;
        donorCtx.setState(DonorStateEnum::kPreparingToDonate);

        ReshardingDonorDocument doc(
            std::move(donorCtx),
            {ShardId{"recipient1"},
             testOptions.isAlsoRecipient ? donorShardId : ShardId{"recipient2"},
             ShardId{"recipient3"}});

        NamespaceString sourceNss =
            NamespaceString::createNamespaceString_forTest("sourcedb.sourcecollection");
        auto sourceUUID = UUID::gen();
        auto commonMetadata = CommonReshardingMetadata(
            UUID::gen(),
            sourceNss,
            sourceUUID,
            resharding::constructTemporaryReshardingNss(sourceNss, sourceUUID),
            BSON("newKey" << 1));
        commonMetadata.setStartTime(getServiceContext()->getFastClockSource()->now());
        commonMetadata.setPerformVerification(testOptions.performVerification);

        ForwardableOperationMetadata fom;
        fom.setVersionContext(
            VersionContext{serverGlobalParams.featureCompatibility.acquireFCVSnapshot()});
        commonMetadata.setForwardableOpMetadata(std::move(fom));

        doc.setCommonReshardingMetadata(std::move(commonMetadata));
        return doc;
    }

    void createSourceCollection(OperationContext* opCtx, const ReshardingDonorDocument& donorDoc) {
        CollectionOptions options;
        options.uuid = donorDoc.getSourceUUID();
        resharding::data_copy::ensureCollectionDropped(opCtx, donorDoc.getSourceNss());
        resharding::data_copy::ensureCollectionExists(opCtx, donorDoc.getSourceNss(), options);

        cloneTimestamp =
            repl::ReplicationCoordinator::get(opCtx)->getMyLastAppliedOpTime().getTimestamp();
    }

    void writeToSourceCollection(OperationContext* opCtx,
                                 const ReshardingDonorDocument& donorDoc,
                                 int numInserts,
                                 int numUpdates,
                                 int numDeletes) {
        ASSERT(numInserts >= numUpdates);
        ASSERT(numInserts >= numDeletes);

        DBDirectClient client(opCtx);

        for (int i = 0; i <= numInserts; i++) {
            client.insert(donorDoc.getSourceNss(), BSON("_id" << i << "x" << i));
        }
        for (int i = 0; i <= numUpdates; i++) {
            client.update(donorDoc.getSourceNss(),
                          BSON("_id" << 0),
                          BSON("$inc" << BSON("x" << 1)),
                          /*upsert=*/false,
                          /*multi=*/false);
        }
        for (int i = 0; i <= numDeletes; i++) {
            client.remove(donorDoc.getSourceNss(), BSON("_id" << i), false);
        }
    }

    void createTemporaryReshardingCollection(OperationContext* opCtx,
                                             const ReshardingDonorDocument& donorDoc) {
        CollectionOptions options;
        options.uuid = donorDoc.getReshardingUUID();
        resharding::data_copy::ensureCollectionDropped(opCtx, donorDoc.getTempReshardingNss());
        resharding::data_copy::ensureCollectionExists(
            opCtx, donorDoc.getTempReshardingNss(), options);
    }

    void awaitDonorState(OperationContext* opCtx,
                         const UUID& reshardingUUID,
                         DonorStateEnum minState) {
        resharding_test_util::assertSoon(opCtx, [&] {
            auto persistedDonorDoc = getPersistedDonorDocumentOptional(opCtx, reshardingUUID);
            return persistedDonorDoc &&
                (persistedDonorDoc->getMutableState().getState() == minState);
        });
    }

    void notifyToStartChangeStreamsMonitor(OperationContext* opCtx,
                                           DonorStateMachine& donor,
                                           const ReshardingDonorDocument& donorDoc) {
        // Wait for the donor to be in the "donating-initial-data" state since the change streams
        // monitor should only start after the clone timestamp has been chosen.
        awaitDonorState(opCtx, donorDoc.getReshardingUUID(), DonorStateEnum::kDonatingInitialData);

        auto status = donor.createAndStartChangeStreamsMonitor(cloneTimestamp).getNoThrow(opCtx);
        if (donorDoc.getPerformVerification()) {
            ASSERT_OK(status);
            checkChangeStreamsMonitor(opCtx, donorDoc, /*documentsDelta=*/boost::none);
            // Perform some writes against the source collection so we can verify the delta later
            // in the test.
            writeToSourceCollection(opCtx, donorDoc, _numInserts, _numUpdates, _numDeletes);
        } else {
            ASSERT_EQ(status, ErrorCodes::IllegalOperation);
        }
    }

    void notifyRecipientsDoneCloning(OperationContext* opCtx, DonorStateMachine& donor) {
        notifyRecipientsDoneCloningNoWait(donor);
        ASSERT_OK(donor.awaitInDonatingOplogEntries().waitNoThrow(opCtx));
    }

    void notifyRecipientsDoneCloningNoWait(DonorStateMachine& donor) {
        donor.onCoordinatorStateAdvanced(CoordinatorStateEnum::kApplying);
    }

    void notifyToStartBlockingWrites(OperationContext* opCtx, DonorStateMachine& donor) {
        notifyToStartBlockingWritesNoWait(donor);
        ASSERT_OK(donor.awaitCriticalSectionAcquired().waitNoThrow(opCtx));
    }

    void notifyToStartBlockingWritesNoWait(DonorStateMachine& donor) {
        donor.onCoordinatorStateAdvanced(CoordinatorStateEnum::kBlockingWrites);
    }

    void awaitChangeStreamsMonitorCompleted(OperationContext* opCtx,
                                            DonorStateMachine& donor,
                                            const ReshardingDonorDocument& donorDoc) {
        auto swDocumentsDelta = donor.awaitChangeStreamsMonitorCompleted().getNoThrow(opCtx);
        if (donorDoc.getPerformVerification()) {
            ASSERT_OK(swDocumentsDelta.getStatus());
            // Verify the delta.
            auto documentsDelta = _numInserts - _numDeletes;
            ASSERT_EQ(swDocumentsDelta.getValue(), documentsDelta);
            checkChangeStreamsMonitor(opCtx, donorDoc, documentsDelta);
        } else {
            ASSERT_EQ(swDocumentsDelta.getStatus(), ErrorCodes::IllegalOperation);
        }
    }

    void notifyReshardingCommitting(OperationContext* opCtx,
                                    DonorStateMachine& donor,
                                    const ReshardingDonorDocument& donorDoc) {
        donor.onCoordinatorStateAdvanced(CoordinatorStateEnum::kCommitting);
        ASSERT_OK(donor.awaitCriticalSectionPromoted().waitNoThrow(opCtx));
    }

    void checkStateDocumentRemoved(OperationContext* opCtx) {
        const auto donorColl = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest{NamespaceString::kDonorReshardingOperationsNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx),
                                         AcquisitionPrerequisites::kRead},
            MODE_IS);
        ASSERT_TRUE(donorColl.exists());
        ASSERT_TRUE(bool(donorColl.getCollectionPtr()->isEmpty(opCtx)));
    }

    boost::optional<ReshardingDonorDocument> getPersistedDonorDocumentOptional(
        OperationContext* opCtx, const UUID& reshardingUUID) {
        boost::optional<ReshardingDonorDocument> doc;
        PersistentTaskStore<ReshardingDonorDocument> store(
            NamespaceString::kDonorReshardingOperationsNamespace);
        store.forEach(opCtx,
                      BSON(ReshardingDonorDocument::kReshardingUUIDFieldName << reshardingUUID),
                      [&](const auto& donorDocument) {
                          doc.emplace(donorDocument);
                          return false;
                      });
        return doc;
    }

    ReshardingDonorDocument getPersistedDonorDocument(OperationContext* opCtx,
                                                      const UUID& reshardingUUID) {
        auto doc = getPersistedDonorDocumentOptional(opCtx, reshardingUUID);
        ASSERT(doc);
        return doc.get();
    }

    void checkChangeStreamsMonitor(OperationContext* opCtx,
                                   const ReshardingDonorDocument& donorDoc,
                                   boost::optional<int64_t> documentsDelta) {
        auto persistedDonorDoc = getPersistedDonorDocument(opCtx, donorDoc.getReshardingUUID());
        auto changeStreamsMonitorCtx = persistedDonorDoc.getChangeStreamsMonitor();
        ASSERT(changeStreamsMonitorCtx);
        ASSERT_EQ(changeStreamsMonitorCtx->getStartAtOperationTime(), cloneTimestamp + 1);
        if (documentsDelta) {
            ASSERT_EQ(changeStreamsMonitorCtx->getDocumentsDelta(), *documentsDelta);
        }
    }

    void runUnrecoverableErrorTest(const TestOptions& testOptions,
                                   DonorStateEnum state,
                                   std::function<void(OperationContext*)> preAbortHook = {}) {
        auto doc = makeStateDocument(testOptions);
        auto instanceId =
            BSON(ReshardingDonorDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();
        createSourceCollection(opCtx.get(), doc);
        if (testOptions.isAlsoRecipient) {
            createTemporaryReshardingCollection(opCtx.get(), doc);
        }

        DonorStateMachine::insertStateDocument(opCtx.get(), doc);
        auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        _advanceDonorToState(opCtx.get(), *donor, doc, state);

        ASSERT_OK(donor->awaitInBlockingWritesOrError().getNoThrow());

        auto persistedDoc = getPersistedDonorDocument(opCtx.get(), doc.getReshardingUUID());
        ASSERT_EQ(persistedDoc.getMutableState().getState(), DonorStateEnum::kError);

        auto abortReason = persistedDoc.getMutableState().getAbortReason();
        ASSERT(abortReason);
        ASSERT_EQ(abortReason->getIntField("code"), ErrorCodes::InternalError);

        if (preAbortHook) {
            preAbortHook(opCtx.get());
        }

        donor->abort(false);
        ASSERT_OK(donor->getCompletionFuture().getNoThrow());
        checkStateDocumentRemoved(opCtx.get());
    }

    // Steps down while the donor is paused after its last write before the kDone pre-check, then
    // lets it validate against a registry that 'makeRegistryStale' changed as secondary oplog
    // application would.
    void runSteppedDownDonorWithStaleRegistryTest(
        std::function<void(const ReshardingDonorDocument&)> makeRegistryStale) {
        auto doc = makeStateDocument({.isAlsoRecipient = false, .performVerification = false});
        auto opCtx = makeOperationContext();
        createSourceCollection(opCtx.get(), doc);
        DonorStateMachine::insertStateDocument(opCtx.get(), doc);
        auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
        notifyRecipientsDoneCloning(opCtx.get(), *donor);
        notifyToStartBlockingWrites(opCtx.get(), *donor);
        awaitChangeStreamsMonitorCompleted(opCtx.get(), *donor, doc);
        ASSERT_OK(donor->awaitInBlockingWritesOrError().getNoThrow());

        unittest::TassertGuard tassertGuard(0);
        // Dropping the source collection is the donor's last write before entering kDone.
        _pauseAfterDrop->arm(doc.getCommonReshardingMetadata().getSourceNss());
        {
            // A failure here must not leave the donor blocked holding locks.
            ON_BLOCK_EXIT([&] { _pauseAfterDrop->resume.set(); });
            notifyReshardingCommitting(opCtx.get(), *donor, doc);
            _pauseAfterDrop->paused.get();
            stepDown();
            makeRegistryStale(doc);
        }

        ASSERT_EQ(donor->getCompletionFuture().getNoThrow(),
                  ErrorCodes::InterruptedDueToReplStateChange);
        // The completion future resolves on cancellation; joining the executor waits for the
        // in-flight kDone attempt to finish inside the guard.
        shutdown();
    }

private:
    void _advanceDonorToState(OperationContext* opCtx,
                              DonorStateMachine& donor,
                              const ReshardingDonorDocument& donorDoc,
                              DonorStateEnum targetState) {
        if (targetState > DonorStateEnum::kDonatingInitialData) {
            notifyToStartChangeStreamsMonitor(opCtx, donor, donorDoc);
        }

        if (targetState >= DonorStateEnum::kDonatingOplogEntries) {
            notifyRecipientsDoneCloning(opCtx, donor);
        }

        if (targetState >= DonorStateEnum::kPreparingToBlockWrites) {
            notifyToStartBlockingWritesNoWait(donor);
        }
    }

    std::shared_ptr<DonorStateTransitionController> _controller;
    std::shared_ptr<ExternalStateForTestImpl> _externalStateImpl;
    PauseAfterDropOpObserver* _pauseAfterDrop = nullptr;  // Owned by _opObserverRegistry.

    // The number of writes after the clone timestamp.
    const int64_t _numInserts = 5;
    const int64_t _numUpdates = 1;
    const int64_t _numDeletes = 2;

    // Set the batch size 1 to test multi-batch processing in unit tests with multiple events.
    unittest::ServerParameterGuard _batchSize{
        "reshardingVerificationChangeStreamsEventsBatchSizeLimit", 1};

    // Run every donor state transition with validation enabled.
    unittest::ServerParameterGuard _validationsFeatureFlag{
        "featureFlagReshardingPrePostConditionsValidations", true};
    unittest::ServerParameterGuard _validationsServerParameter{
        "reshardingPerformPrePostConditionValidations", true};

protected:
    // The clone timestamp is set per test case after creating the source collection.
    Timestamp cloneTimestamp;
};

TEST_F(ReshardingDonorServiceTest, CanTransitionThroughEachStateToCompletion) {
    for (auto& testOptions : makeAllTestOptions()) {
        LOGV2(5641800,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);

        auto doc = makeStateDocument(testOptions);
        auto opCtx = makeOperationContext();

        createSourceCollection(opCtx.get(), doc);
        if (testOptions.isAlsoRecipient) {
            createTemporaryReshardingCollection(opCtx.get(), doc);
        }

        DonorStateMachine::insertStateDocument(opCtx.get(), doc);
        auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
        notifyRecipientsDoneCloning(opCtx.get(), *donor);
        notifyToStartBlockingWrites(opCtx.get(), *donor);
        awaitChangeStreamsMonitorCompleted(opCtx.get(), *donor, doc);
        notifyReshardingCommitting(opCtx.get(), *donor, doc);

        ASSERT_OK(donor->getCompletionFuture().getNoThrow());
        checkStateDocumentRemoved(opCtx.get());
    }
}

TEST_F(ReshardingDonorServiceTest, FailedDoneValidationStillReleasesCriticalSection) {
    TestOptions testOptions{.isAlsoRecipient = false, .performVerification = false};

    auto doc = makeStateDocument(testOptions);
    auto opCtx = makeOperationContext();

    createSourceCollection(opCtx.get(), doc);

    DonorStateMachine::insertStateDocument(opCtx.get(), doc);
    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
    notifyRecipientsDoneCloning(opCtx.get(), *donor);
    notifyToStartBlockingWrites(opCtx.get(), *donor);
    awaitChangeStreamsMonitorCompleted(opCtx.get(), *donor, doc);

    FailPointEnableBlock failpoint("reshardingDonorCorruptContextBeforeValidation",
                                   FailPoint::ModeOptions{.mode = FailPoint::nTimes, .val = 1});
    unittest::TassertGuard tassertGuard(1);

    notifyReshardingCommitting(opCtx.get(), *donor, doc);

    ASSERT_OK(donor->getCompletionFuture().getNoThrow());
    checkStateDocumentRemoved(opCtx.get());
}

TEST_F(ReshardingDonorServiceTest, FailedErrorValidationStillRecordsAbortReason) {
    externalState()->throwUnrecoverableErrorIn(DonorStateEnum::kDonatingInitialData,
                                               kUpdateCoordinatorDocument);

    FailPointEnableBlock failpoint("reshardingDonorCorruptContextBeforeValidation",
                                   FailPoint::ModeOptions{.mode = FailPoint::nTimes, .val = 1});
    unittest::TassertGuard tassertGuard(1);

    runUnrecoverableErrorTest(TestOptions{.isAlsoRecipient = false, .performVerification = false},
                              DonorStateEnum::kDonatingInitialData);
}

TEST_F(ReshardingDonorServiceTest, PostValidationFailureBeforeBlockingWritesAborts) {
    const std::vector<DonorStateEnum> throwingEdges{DonorStateEnum::kDonatingInitialData,
                                                    DonorStateEnum::kDonatingOplogEntries,
                                                    DonorStateEnum::kPreparingToBlockWrites};
    for (const auto edge : throwingEdges) {
        LOGV2(13798302,
              "Forcing a post-transition validation failure",
              "edge"_attr = idl::serialize(edge));

        FailPointEnableBlock failpoint("reshardingDonorCorruptContextBeforeValidation",
                                       BSON("post" << true << "state" << static_cast<int>(edge)));
        unittest::TassertGuard tassertGuard(1);

        auto doc = makeStateDocument({.isAlsoRecipient = false, .performVerification = false});
        auto opCtx = makeOperationContext();
        createSourceCollection(opCtx.get(), doc);
        DonorStateMachine::insertStateDocument(opCtx.get(), doc);
        auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        if (edge > DonorStateEnum::kDonatingInitialData) {
            notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
        }
        if (edge >= DonorStateEnum::kDonatingOplogEntries) {
            notifyRecipientsDoneCloningNoWait(*donor);
        }
        if (edge >= DonorStateEnum::kPreparingToBlockWrites) {
            notifyToStartBlockingWritesNoWait(*donor);
        }

        ASSERT_OK(donor->awaitInBlockingWritesOrError().getNoThrow());

        auto persisted = getPersistedDonorDocument(opCtx.get(), doc.getReshardingUUID());
        ASSERT_EQ(persisted.getMutableState().getState(), DonorStateEnum::kError);
        auto abortReason = persisted.getMutableState().getAbortReason();
        ASSERT(abortReason);
        ASSERT_EQ(abortReason->getIntField("code"), ErrorCodes::ReshardingPostconditionFailure);

        donor->abort(false);
        ASSERT_OK(donor->getCompletionFuture().getNoThrow());
        checkStateDocumentRemoved(opCtx.get());
    }
}

TEST_F(ReshardingDonorServiceTest, PreValidationFailureBeforeDoneAborts) {
    const std::vector<DonorStateEnum> throwingEdges{DonorStateEnum::kDonatingInitialData,
                                                    DonorStateEnum::kDonatingOplogEntries,
                                                    DonorStateEnum::kPreparingToBlockWrites,
                                                    DonorStateEnum::kBlockingWrites};
    for (const auto edge : throwingEdges) {
        LOGV2(13798500,
              "Forcing a pre-transition validation failure",
              "edge"_attr = idl::serialize(edge));

        FailPointEnableBlock failpoint("reshardingDonorCorruptContextBeforeValidation",
                                       BSON("state" << static_cast<int>(edge)));
        unittest::TassertGuard tassertGuard(1);

        auto doc = makeStateDocument({.isAlsoRecipient = false, .performVerification = false});
        auto opCtx = makeOperationContext();
        createSourceCollection(opCtx.get(), doc);
        DonorStateMachine::insertStateDocument(opCtx.get(), doc);
        auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        if (edge > DonorStateEnum::kDonatingInitialData) {
            notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
        }
        if (edge >= DonorStateEnum::kDonatingOplogEntries) {
            notifyRecipientsDoneCloningNoWait(*donor);
        }
        if (edge >= DonorStateEnum::kPreparingToBlockWrites) {
            notifyToStartBlockingWritesNoWait(*donor);
        }

        ASSERT_OK(donor->awaitInBlockingWritesOrError().getNoThrow());

        auto persisted = getPersistedDonorDocument(opCtx.get(), doc.getReshardingUUID());
        ASSERT_EQ(persisted.getMutableState().getState(), DonorStateEnum::kError);
        auto abortReason = persisted.getMutableState().getAbortReason();
        ASSERT(abortReason);
        ASSERT_EQ(abortReason->getIntField("code"), ErrorCodes::ReshardingPreconditionFailure);

        // Only the kBlockingWrites edge fails after the critical section is acquired.
        const auto critSecReason =
            BSON("command" << "resharding_donor"
                           << "collection" << doc.getSourceNss().toString_forTest());
        auto* recoveryService = ShardingRecoveryService::get(opCtx.get());
        ASSERT_EQ(
            edge == DonorStateEnum::kBlockingWrites,
            recoveryService->isCriticalSectionHeld(opCtx.get(), doc.getSourceNss(), critSecReason));

        donor->abort(false);
        ASSERT_OK(donor->getCompletionFuture().getNoThrow());
        checkStateDocumentRemoved(opCtx.get());
        ASSERT_FALSE(
            recoveryService->isCriticalSectionHeld(opCtx.get(), doc.getSourceNss(), critSecReason));
    }
}

TEST_F(ReshardingDonorServiceTest, PostValidationFailureAtBlockingWritesIsNonThrowing) {
    TestOptions testOptions{.isAlsoRecipient = false, .performVerification = false};

    auto doc = makeStateDocument(testOptions);
    auto opCtx = makeOperationContext();
    createSourceCollection(opCtx.get(), doc);
    DonorStateMachine::insertStateDocument(opCtx.get(), doc);
    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
    notifyRecipientsDoneCloning(opCtx.get(), *donor);

    FailPointEnableBlock failpoint(
        "reshardingDonorCorruptContextBeforeValidation",
        BSON("post" << true << "state" << static_cast<int>(DonorStateEnum::kBlockingWrites)));
    unittest::TassertGuard tassertGuard(1);

    notifyToStartBlockingWrites(opCtx.get(), *donor);
    awaitChangeStreamsMonitorCompleted(opCtx.get(), *donor, doc);
    notifyReshardingCommitting(opCtx.get(), *donor, doc);

    ASSERT_OK(donor->getCompletionFuture().getNoThrow());
    checkStateDocumentRemoved(opCtx.get());
}

TEST_F(ReshardingDonorServiceTest, FailedDonePostValidationStillReleasesCriticalSection) {
    TestOptions testOptions{.isAlsoRecipient = false, .performVerification = false};

    auto doc = makeStateDocument(testOptions);
    auto opCtx = makeOperationContext();
    createSourceCollection(opCtx.get(), doc);
    DonorStateMachine::insertStateDocument(opCtx.get(), doc);
    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
    notifyRecipientsDoneCloning(opCtx.get(), *donor);
    notifyToStartBlockingWrites(opCtx.get(), *donor);
    awaitChangeStreamsMonitorCompleted(opCtx.get(), *donor, doc);

    FailPointEnableBlock failpoint(
        "reshardingDonorCorruptContextBeforeValidation",
        BSON("post" << true << "state" << static_cast<int>(DonorStateEnum::kDone)));
    unittest::TassertGuard tassertGuard(1);

    notifyReshardingCommitting(opCtx.get(), *donor, doc);

    ASSERT_OK(donor->getCompletionFuture().getNoThrow());
    checkStateDocumentRemoved(opCtx.get());
}

TEST_F(ReshardingDonorServiceTest, FailedErrorPostValidationStillRecordsAbortReason) {
    externalState()->throwUnrecoverableErrorIn(DonorStateEnum::kDonatingInitialData,
                                               kUpdateCoordinatorDocument);

    FailPointEnableBlock failpoint(
        "reshardingDonorCorruptContextBeforeValidation",
        BSON("post" << true << "state" << static_cast<int>(DonorStateEnum::kError)));
    unittest::TassertGuard tassertGuard(1);

    runUnrecoverableErrorTest(TestOptions{.isAlsoRecipient = false, .performVerification = false},
                              DonorStateEnum::kDonatingInitialData,
                              [&](OperationContext* opCtx) {
                                  // awaitInBlockingWritesOrError() is fulfilled before
                                  // post-transition validation reads the donor document. Aborting
                                  // earlier would interrupt that read and skip the validation.
                                  failpoint.wait(opCtx, 1);
                              });
}

TEST_F(ReshardingDonorServiceTest, MissingRegistryEntryFailsDoneValidation) {
    auto doc = makeStateDocument({.isAlsoRecipient = false, .performVerification = false});
    auto opCtx = makeOperationContext();
    createSourceCollection(opCtx.get(), doc);
    DonorStateMachine::insertStateDocument(opCtx.get(), doc);
    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
    notifyRecipientsDoneCloning(opCtx.get(), *donor);
    notifyToStartBlockingWrites(opCtx.get(), *donor);
    awaitChangeStreamsMonitorCompleted(opCtx.get(), *donor, doc);
    // Critical section acquisition precedes the blocking-writes transition.
    ASSERT_OK(donor->awaitInBlockingWritesOrError().getNoThrow());

    // The blocking-writes post check may still be running; it has no registry rule.
    LocalReshardingOperationsRegistry::get().unregisterOperation(
        LocalReshardingOperationsRegistry::Role::kDonor, doc.getCommonReshardingMetadata());
    unittest::TassertGuard tassertGuard(1);

    notifyReshardingCommitting(opCtx.get(), *donor, doc);

    ASSERT_OK(donor->getCompletionFuture().getNoThrow());
    checkStateDocumentRemoved(opCtx.get());
}

TEST_F(ReshardingDonorServiceTest, SteppedDownDonorIgnoresRegistryEntryRemovedByNewPrimary) {
    runSteppedDownDonorWithStaleRegistryTest([](const ReshardingDonorDocument& doc) {
        LocalReshardingOperationsRegistry::get().unregisterOperation(
            LocalReshardingOperationsRegistry::Role::kDonor, doc.getCommonReshardingMetadata());
    });
}

TEST_F(ReshardingDonorServiceTest, SteppedDownDonorIgnoresAmbiguousRegistryNamespace) {
    auto& registry = LocalReshardingOperationsRegistry::get();
    boost::optional<CommonReshardingMetadata> other;
    ON_BLOCK_EXIT([&] {
        if (other) {
            registry.unregisterOperation(LocalReshardingOperationsRegistry::Role::kDonor, *other);
        }
    });
    runSteppedDownDonorWithStaleRegistryTest([&](const ReshardingDonorDocument& doc) {
        other = doc.getCommonReshardingMetadata();
        other->setReshardingUUID(UUID::gen());
        registry.registerOperation(LocalReshardingOperationsRegistry::Role::kDonor, *other);
    });
}

TEST_F(ReshardingDonorServiceTest, WritesNoOpOplogEntryOnReshardingBegin) {
    boost::optional<PauseDuringStateTransitions> donatingInitialDataTransitionGuard;
    donatingInitialDataTransitionGuard.emplace(controller(), DonorStateEnum::kDonatingInitialData);

    auto doc = makeStateDocument({.isAlsoRecipient = false});
    auto opCtx = makeOperationContext();
    auto rawOpCtx = opCtx.get();
    DonorStateMachine::insertStateDocument(rawOpCtx, doc);
    auto donor = DonorStateMachine::getOrCreate(rawOpCtx, _service, doc.toBSON());

    donatingInitialDataTransitionGuard->wait(DonorStateEnum::kDonatingInitialData);
    stepDown();
    donatingInitialDataTransitionGuard.reset();
    ASSERT_EQ(donor->getCompletionFuture().getNoThrow(),
              ErrorCodes::InterruptedDueToReplStateChange);

    DBDirectClient client(opCtx.get());
    NamespaceString sourceNss =
        NamespaceString::createNamespaceString_forTest("sourcedb", "sourcecollection");
    FindCommandRequest findRequest{NamespaceString::kRsOplogNamespace};
    findRequest.setFilter(BSON("ns" << sourceNss.toString_forTest()));
    auto cursor = client.find(std::move(findRequest));

    ASSERT_TRUE(cursor->more()) << "Found no oplog entries for source collection";
    repl::OplogEntry op(cursor->next());
    ASSERT_FALSE(cursor->more()) << "Found multiple oplog entries for source collection: "
                                 << op.getEntry() << " and " << cursor->nextSafe();

    ReshardBeginChangeEventO2Field expectedChangeEvent{sourceNss, doc.getReshardingUUID()};
    auto receivedChangeEvent = ReshardBeginChangeEventO2Field::parse(
        *op.getObject2(), IDLParserContext("ReshardBeginChangeEventO2Field"));

    ASSERT_EQ(idl::serialize(op.getOpType()), idl::serialize(repl::OpTypeEnum::kNoop))
        << op.getEntry();
    ASSERT_EQ(*op.getUuid(), doc.getSourceUUID()) << op.getEntry();
    ASSERT_EQ(op.getObject()["msg"].type(), BSONType::string) << op.getEntry();
    ASSERT_EQ(receivedChangeEvent, expectedChangeEvent);
    ASSERT_TRUE(op.getFromMigrate());
    ASSERT_FALSE(bool(op.getDestinedRecipient())) << op.getEntry();
}

TEST_F(ReshardingDonorServiceTest, WritesNoOpOplogEntryToGenerateMinFetchTimestamp) {
    boost::optional<PauseDuringStateTransitions> donatingInitialDataTransitionGuard;
    donatingInitialDataTransitionGuard.emplace(controller(), DonorStateEnum::kDonatingInitialData);

    auto doc = makeStateDocument({.isAlsoRecipient = false});
    auto opCtx = makeOperationContext();
    DonorStateMachine::insertStateDocument(opCtx.get(), doc);
    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    donatingInitialDataTransitionGuard->wait(DonorStateEnum::kDonatingInitialData);
    stepDown();
    donatingInitialDataTransitionGuard.reset();

    ASSERT_EQ(donor->getCompletionFuture().getNoThrow(),
              ErrorCodes::InterruptedDueToReplStateChange);

    DBDirectClient client(opCtx.get());
    FindCommandRequest findRequest{NamespaceString::kRsOplogNamespace};
    findRequest.setFilter(
        BSON("ns" << redactTenant(NamespaceString::kForceOplogBatchBoundaryNamespace)));
    auto cursor = client.find(std::move(findRequest));

    ASSERT_TRUE(cursor->more()) << "Found no oplog entries for source collection";
    repl::OplogEntry op(cursor->next());
    ASSERT_FALSE(cursor->more()) << "Found multiple oplog entries for source collection: "
                                 << op.getEntry() << " and " << cursor->nextSafe();

    ASSERT_EQ(idl::serialize(op.getOpType()), idl::serialize(repl::OpTypeEnum::kNoop))
        << op.getEntry();
    ASSERT_FALSE(op.getUuid()) << op.getEntry();
    ASSERT_EQ(op.getObject()["msg"].type(), BSONType::string) << op.getEntry();
    ASSERT_FALSE(bool(op.getObject2())) << op.getEntry();
    ASSERT_FALSE(bool(op.getDestinedRecipient())) << op.getEntry();
}

TEST_F(ReshardingDonorServiceTest, WritesFinalReshardOpOplogEntriesWhileWritesBlocked) {
    boost::optional<PauseDuringStateTransitions> blockingWritesTransitionGuard;
    blockingWritesTransitionGuard.emplace(controller(), DonorStateEnum::kBlockingWrites);

    auto doc = makeStateDocument({.isAlsoRecipient = false});
    auto opCtx = makeOperationContext();
    DonorStateMachine::insertStateDocument(opCtx.get(), doc);
    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
    notifyRecipientsDoneCloning(opCtx.get(), *donor);
    notifyToStartBlockingWrites(opCtx.get(), *donor);

    blockingWritesTransitionGuard->wait(DonorStateEnum::kBlockingWrites);
    stepDown();
    blockingWritesTransitionGuard.reset();

    ASSERT_EQ(donor->getCompletionFuture().getNoThrow(),
              ErrorCodes::InterruptedDueToReplStateChange);

    DBDirectClient client(opCtx.get());
    FindCommandRequest findRequest{NamespaceString::kRsOplogNamespace};
    findRequest.setFilter(BSON("o2.type" << resharding::kReshardFinalOpLogType));
    auto cursor = client.find(std::move(findRequest));

    ASSERT_TRUE(cursor->more()) << "Found no oplog entries for source collection";

    ReshardBlockingWritesChangeEventO2Field expectedChangeEvent{
        doc.getSourceNss(),
        doc.getReshardingUUID(),
        std::string{resharding::kReshardFinalOpLogType},
    };

    for (const auto& recipientShardId : doc.getRecipientShards()) {
        ASSERT_TRUE(cursor->more()) << "Didn't find finalReshardOp entry for source collection";
        repl::OplogEntry op(cursor->next());

        auto receivedChangeEvent = ReshardBlockingWritesChangeEventO2Field::parse(
            *op.getObject2(), IDLParserContext("ReshardBlockingWritesChangeEventO2Field"));

        ASSERT_EQ(idl::serialize(op.getOpType()), idl::serialize(repl::OpTypeEnum::kNoop))
            << op.getEntry();
        ASSERT_EQ(op.getUuid(), doc.getSourceUUID()) << op.getEntry();
        ASSERT_EQ(op.getDestinedRecipient(), recipientShardId) << op.getEntry();
        ASSERT_EQ(op.getObject()["msg"].type(), BSONType::string) << op.getEntry();
        ASSERT_TRUE(bool(op.getObject2())) << op.getEntry();
        ASSERT_EQ(receivedChangeEvent, expectedChangeEvent);
    }

    ASSERT_FALSE(cursor->more()) << "Found extra oplog entry for source collection: "
                                 << cursor->nextSafe();
}

TEST_F(ReshardingDonorServiceTest, StepDownStepUpEachTransition) {
    const std::vector<DonorStateEnum> donorStates{DonorStateEnum::kDonatingInitialData,
                                                  DonorStateEnum::kDonatingOplogEntries,
                                                  DonorStateEnum::kPreparingToBlockWrites,
                                                  DonorStateEnum::kBlockingWrites,
                                                  DonorStateEnum::kDone};

    const std::vector<std::pair<DonorStateEnum, bool>> donorStateTransitions{
        {DonorStateEnum::kDonatingInitialData, false},
        {DonorStateEnum::kDonatingOplogEntries, false},
        {DonorStateEnum::kPreparingToBlockWrites, false},
        {DonorStateEnum::kBlockingWrites, false},
        {DonorStateEnum::kBlockingWrites, true},
        {DonorStateEnum::kDone, true}};

    for (auto& testOptions : makeAllTestOptions()) {
        LOGV2(5641801,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);

        PauseDuringStateTransitions stateTransitionsGuard{controller(), donorStates};
        auto doc = makeStateDocument(testOptions);
        auto instanceId =
            BSON(ReshardingDonorDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();

        auto prevState = DonorStateEnum::kUnused;
        for (const auto& [state, critSecHeld] : donorStateTransitions) {
            // The kBlockingWrite state is interrupted twice so we don't unset the guard until after
            // the second time.
            bool shouldUnsetPrevState = !(state == DonorStateEnum::kBlockingWrites && critSecHeld);
            auto donor = [&] {
                if (prevState == DonorStateEnum::kUnused) {
                    createSourceCollection(opCtx.get(), doc);
                    if (testOptions.isAlsoRecipient) {
                        createTemporaryReshardingCollection(opCtx.get(), doc);
                    }

                    DonorStateMachine::insertStateDocument(opCtx.get(), doc);
                    return DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());
                } else {
                    auto [maybeDonor, isPausedOrShutdown] =
                        DonorStateMachine::lookup(opCtx.get(), _service, instanceId);
                    ASSERT_TRUE(maybeDonor);
                    ASSERT_FALSE(isPausedOrShutdown);

                    // Allow the transition to prevState to succeed on this primary-only service
                    // instance.
                    if (shouldUnsetPrevState) {
                        stateTransitionsGuard.unset(prevState);
                    }
                    return *maybeDonor;
                }
            }();

            // Signal a change in the coordinator's state for the donor state transition dependent
            // on it.
            switch (state) {
                case DonorStateEnum::kDonatingOplogEntries: {
                    notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
                    notifyRecipientsDoneCloningNoWait(*donor);
                    break;
                }
                case DonorStateEnum::kPreparingToBlockWrites: {
                    notifyToStartBlockingWritesNoWait(*donor);
                    break;
                }
                case DonorStateEnum::kBlockingWrites: {
                    // A shard version refresh cannot be triggered once the critical section has
                    // been acquired. We intentionally test the DonorStateEnum::kBlockingWrites
                    // transition being triggered two different ways:
                    //
                    //   - The first transition would wait for the RecoverRefreshThread to
                    //     notify the donor about the CoordinatorStateEnum::kBlockingWrites state.
                    //
                    //   - The second transition would rely on the donor having already written down
                    //     DonorStateEnum::kPreparingToBlockWrites as a result of the
                    //     RecoverRefreshThread having already been notified the donor about the
                    //     CoordinatorStateEnum::kBlockingWrites state before.
                    if (!critSecHeld) {
                        notifyToStartBlockingWrites(opCtx.get(), *donor);
                    }
                    break;
                }
                case DonorStateEnum::kDone: {
                    awaitChangeStreamsMonitorCompleted(opCtx.get(), *donor, doc);
                    notifyReshardingCommitting(opCtx.get(), *donor, doc);
                    break;
                }
                default:
                    break;
            }

            // Step down before the transition to state can complete.
            stateTransitionsGuard.wait(state);
            stepDown();

            ASSERT_EQ(donor->getCompletionFuture().getNoThrow(),
                      ErrorCodes::InterruptedDueToReplStateChange);

            prevState = state;

            donor.reset();
            stepUp(opCtx.get());
        }

        // Finally complete the operation and ensure its success.
        auto [maybeDonor, isPausedOrShutdown] =
            DonorStateMachine::lookup(opCtx.get(), _service, instanceId);
        ASSERT_TRUE(maybeDonor);
        ASSERT_FALSE(isPausedOrShutdown);

        auto donor = *maybeDonor;
        stateTransitionsGuard.unset(DonorStateEnum::kDone);

        awaitChangeStreamsMonitorCompleted(opCtx.get(), *donor, doc);
        notifyReshardingCommitting(opCtx.get(), *donor, doc);
        ASSERT_OK(donor->getCompletionFuture().getNoThrow());
        checkStateDocumentRemoved(opCtx.get());
    }
}

TEST_F(ReshardingDonorServiceTest, ReportForCurrentOpAfterCompletion) {
    const auto donorState = DonorStateEnum::kDonatingInitialData;

    PauseDuringStateTransitions stateTransitionsGuard{controller(), donorState};
    auto doc = makeStateDocument({.isAlsoRecipient = false});
    auto instanceId =
        BSON(ReshardingDonorDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

    auto opCtx = makeOperationContext();
    auto donor = [&] {
        createSourceCollection(opCtx.get(), doc);

        DonorStateMachine::insertStateDocument(opCtx.get(), doc);
        return DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());
    }();

    // Step down before the transition to state can complete.
    stateTransitionsGuard.wait(donorState);
    stepDown();
    stateTransitionsGuard.unset(donorState);

    // At this point, the resharding metrics will have been unregistered from the cumulative metrics
    ASSERT_EQ(donor->getCompletionFuture().getNoThrow(),
              ErrorCodes::InterruptedDueToReplStateChange);

    // Now call step up. The old donor object has not yet been destroyed because we still hold
    // a shared pointer to it ('donor') - this can happen in production after a failover if a
    // state machine is slow to clean up.
    stepUp(opCtx.get());

    // Assert that the old donor object will return a currentOp report, because the resharding
    // metrics still exist on the coordinator object itelf.
    ASSERT(donor->reportForCurrentOp(MongoProcessInterface::CurrentOpConnectionsMode::kExcludeIdle,
                                     MongoProcessInterface::CurrentOpSessionsMode::kIncludeIdle));

    // Ensure the new donor started up successfully (and thus, registered new resharding metrics),
    // despite the "zombie" state machine still existing.
    auto [maybeDonor, isPausedOrShutdown] =
        DonorStateMachine::lookup(opCtx.get(), _service, instanceId);
    ASSERT_TRUE(maybeDonor);
    ASSERT_FALSE(isPausedOrShutdown);
    auto newDonor = *maybeDonor;
    ASSERT_NE(donor, newDonor);

    // No need to finish the resharding op, so we just cancel the op.
    newDonor->abort(false);
    ASSERT_OK(newDonor->getCompletionFuture().getNoThrow());
}

using ReshardingDonorServiceTestDeathTest = ReshardingDonorServiceTest;
DEATH_TEST_REGEX_F(ReshardingDonorServiceTestDeathTest, CommitFn, "4457001.*tripwire") {
    for (auto& testOptions : makeAllTestOptions()) {
        LOGV2(9858405,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);
        auto doc = makeStateDocument(testOptions);
        auto opCtx = makeOperationContext();

        createSourceCollection(opCtx.get(), doc);
        if (testOptions.isAlsoRecipient) {
            createTemporaryReshardingCollection(opCtx.get(), doc);
        }

        DonorStateMachine::insertStateDocument(opCtx.get(), doc);
        auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
        notifyRecipientsDoneCloning(opCtx.get(), *donor);

        ASSERT_THROWS_CODE(donor->commit(), DBException, ErrorCodes::ReshardCollectionInProgress);

        notifyToStartBlockingWrites(opCtx.get(), *donor);
        awaitChangeStreamsMonitorCompleted(opCtx.get(), *donor, doc);

        donor->awaitInBlockingWritesOrError().get();

        donor->commit();

        ASSERT_OK(donor->getCompletionFuture().getNoThrow());
    }
}

TEST_F(ReshardingDonorServiceTest, DropsSourceCollectionWhenDone) {
    auto doc = makeStateDocument({.isAlsoRecipient = false});
    auto opCtx = makeOperationContext();

    createSourceCollection(opCtx.get(), doc);

    DonorStateMachine::insertStateDocument(opCtx.get(), doc);
    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
    notifyRecipientsDoneCloning(opCtx.get(), *donor);
    notifyToStartBlockingWrites(opCtx.get(), *donor);

    {
        const auto coll = acquireCollection(
            opCtx.get(),
            CollectionAcquisitionRequest{doc.getSourceNss(),
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx.get()),
                                         AcquisitionPrerequisites::kRead},
            MODE_IS);
        ASSERT_TRUE(coll.exists());
        ASSERT_EQ(coll.uuid(), doc.getSourceUUID());
    }

    awaitChangeStreamsMonitorCompleted(opCtx.get(), *donor, doc);
    notifyReshardingCommitting(opCtx.get(), *donor, doc);
    ASSERT_OK(donor->getCompletionFuture().getNoThrow());
    checkStateDocumentRemoved(opCtx.get());

    {
        const auto coll = acquireCollection(
            opCtx.get(),
            CollectionAcquisitionRequest{doc.getSourceNss(),
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx.get()),
                                         AcquisitionPrerequisites::kRead},
            MODE_IS);
        ASSERT_FALSE(coll.exists());
    }
}

TEST_F(ReshardingDonorServiceTest, RenamesTemporaryReshardingCollectionWhenDone) {
    auto doc = makeStateDocument({.isAlsoRecipient = true});
    auto opCtx = makeOperationContext();

    createSourceCollection(opCtx.get(), doc);
    createTemporaryReshardingCollection(opCtx.get(), doc);

    DonorStateMachine::insertStateDocument(opCtx.get(), doc);
    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
    notifyRecipientsDoneCloning(opCtx.get(), *donor);
    notifyToStartBlockingWrites(opCtx.get(), *donor);

    {
        const auto coll = acquireCollection(
            opCtx.get(),
            CollectionAcquisitionRequest{doc.getSourceNss(),
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx.get()),
                                         AcquisitionPrerequisites::kRead},
            MODE_IS);
        ASSERT_TRUE(coll.exists());
        ASSERT_EQ(coll.uuid(), doc.getSourceUUID());
    }

    awaitChangeStreamsMonitorCompleted(opCtx.get(), *donor, doc);
    notifyReshardingCommitting(opCtx.get(), *donor, doc);
    ASSERT_OK(donor->getCompletionFuture().getNoThrow());
    checkStateDocumentRemoved(opCtx.get());

    {
        const auto coll = acquireCollection(
            opCtx.get(),
            CollectionAcquisitionRequest{doc.getSourceNss(),
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx.get()),
                                         AcquisitionPrerequisites::kRead},
            MODE_IS);
        ASSERT_TRUE(coll.exists());
        ASSERT_EQ(coll.uuid(), doc.getReshardingUUID());
    }
}

TEST_F(ReshardingDonorServiceTest, CompletesWithStepdownAfterAbort) {
    for (auto& testOptions : makeAllTestOptions()) {
        LOGV2(5641802,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);

        boost::optional<PauseDuringStateTransitions> doneTransitionGuard;
        doneTransitionGuard.emplace(controller(), DonorStateEnum::kDone);

        auto doc = makeStateDocument(testOptions);
        auto instanceId =
            BSON(ReshardingDonorDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();

        createSourceCollection(opCtx.get(), doc);
        if (testOptions.isAlsoRecipient) {
            createTemporaryReshardingCollection(opCtx.get(), doc);
        }

        DonorStateMachine::insertStateDocument(opCtx.get(), doc);
        auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
        notifyRecipientsDoneCloning(opCtx.get(), *donor);
        // The call to notifyToStartBlockingWrites() is skipped here because the donor is being
        // notified that the resharding operation is aborting before the donor would have
        // transitioned to kBlockingWrites.
        donor->abort(false);

        // Step down before the transition to kDone can complete.
        doneTransitionGuard->wait(DonorStateEnum::kDone);
        stepDown();

        ASSERT_EQ(donor->getCompletionFuture().getNoThrow(),
                  ErrorCodes::InterruptedDueToReplStateChange);

        donor.reset();
        stepUp(opCtx.get());

        auto [maybeDonor, isPausedOrShutdown] =
            DonorStateMachine::lookup(opCtx.get(), _service, instanceId);
        ASSERT_TRUE(maybeDonor);
        ASSERT_FALSE(isPausedOrShutdown);

        donor = *maybeDonor;
        doneTransitionGuard.reset();

        donor->abort(false);
        ASSERT_OK(donor->getCompletionFuture().getNoThrow());
        checkStateDocumentRemoved(opCtx.get());

        {
            const auto coll =
                acquireCollection(opCtx.get(),
                                  CollectionAcquisitionRequest{
                                      doc.getSourceNss(),
                                      PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                      repl::ReadConcernArgs::get(opCtx.get()),
                                      AcquisitionPrerequisites::kRead},
                                  MODE_IS);
            ASSERT_TRUE(coll.exists());
            ASSERT_EQ(coll.uuid(), doc.getSourceUUID());
        }
    }
}

TEST_F(ReshardingDonorServiceTest, StepDownBeforeRunFulfillsCompletionPromise) {
    auto& fp = repl::PrimaryOnlyServiceHangBeforeRunningInstance;
    auto timesEntered = fp.setMode(FailPoint::alwaysOn);

    auto doc = makeStateDocument({.isAlsoRecipient = false});
    auto opCtx = makeOperationContext();
    DonorStateMachine::insertStateDocument(opCtx.get(), doc);
    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    fp.waitForTimesEntered(timesEntered + 1);
    stepDown();

    ASSERT_EQ(donor->getCompletionFuture().getNoThrow(),
              ErrorCodes::InterruptedDueToReplStateChange);

    fp.setMode(FailPoint::off);
}

TEST_F(ReshardingDonorServiceTest, RetainsSourceCollectionOnAbort) {
    for (auto& testOptions : makeAllTestOptions()) {
        LOGV2(5641803,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);

        auto doc = makeStateDocument(testOptions);
        auto opCtx = makeOperationContext();

        createSourceCollection(opCtx.get(), doc);
        if (testOptions.isAlsoRecipient) {
            createTemporaryReshardingCollection(opCtx.get(), doc);
        }

        DonorStateMachine::insertStateDocument(opCtx.get(), doc);
        auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
        notifyRecipientsDoneCloning(opCtx.get(), *donor);
        notifyToStartBlockingWrites(opCtx.get(), *donor);

        {
            const auto coll =
                acquireCollection(opCtx.get(),
                                  CollectionAcquisitionRequest{
                                      doc.getSourceNss(),
                                      PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                      repl::ReadConcernArgs::get(opCtx.get()),
                                      AcquisitionPrerequisites::kRead},
                                  MODE_IS);
            ASSERT_TRUE(coll.exists());
            ASSERT_EQ(coll.uuid(), doc.getSourceUUID());
        }

        donor->abort(false);
        ASSERT_OK(donor->getCompletionFuture().getNoThrow());
        checkStateDocumentRemoved(opCtx.get());

        {
            const auto coll =
                acquireCollection(opCtx.get(),
                                  CollectionAcquisitionRequest{
                                      doc.getSourceNss(),
                                      PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                      repl::ReadConcernArgs::get(opCtx.get()),
                                      AcquisitionPrerequisites::kRead},
                                  MODE_IS);
            ASSERT_TRUE(coll.exists());
            ASSERT_EQ(coll.uuid(), doc.getSourceUUID());
        }
    }
}

TEST_F(ReshardingDonorServiceTest, TruncatesXLErrorOnDonorDocument) {
    for (auto& testOptions : makeAllTestOptions()) {
        LOGV2(5568601,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);

        std::string xlErrMsg(6000, 'x');
        FailPointEnableBlock failpoint("reshardingDonorFailsAfterTransitionToDonatingOplogEntries",
                                       BSON("errmsg" << xlErrMsg));

        auto doc = makeStateDocument(testOptions);
        auto opCtx = makeOperationContext();
        DonorStateMachine::insertStateDocument(opCtx.get(), doc);
        auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
        notifyRecipientsDoneCloning(opCtx.get(), *donor);

        auto localTransitionToErrorFuture = donor->awaitInBlockingWritesOrError();
        ASSERT_OK(localTransitionToErrorFuture.getNoThrow());

        // The donor still waits for the abort decision from the coordinator despite it having
        // errored locally. It is therefore safe to check its local state document until
        // DonorStateMachine::abort() is called.
        {
            auto persistedDonorDocument =
                getPersistedDonorDocument(opCtx.get(), doc.getReshardingUUID());
            ASSERT_EQ(persistedDonorDocument.getMutableState().getState(), DonorStateEnum::kError);
            auto persistedAbortReasonBSON =
                persistedDonorDocument.getMutableState().getAbortReason();
            ASSERT(persistedAbortReasonBSON);
            // The actual abortReason will be slightly larger than kReshardErrorMaxBytes bytes due
            // to the primitive truncation algorithm - Check that the total size is less than
            // kReshardErrorMaxBytes + a couple additional bytes to provide a buffer for the field
            // name sizes.
            int maxReshardErrorBytesCeiling = resharding::kReshardErrorMaxBytes + 200;
            ASSERT_LT(persistedAbortReasonBSON->objsize(), maxReshardErrorBytesCeiling);
            ASSERT_EQ(persistedAbortReasonBSON->getIntField("code"),
                      ErrorCodes::ReshardCollectionTruncatedError);
        }

        donor->abort(false);
        ASSERT_OK(donor->getCompletionFuture().getNoThrow());
        checkStateDocumentRemoved(opCtx.get());
    }
}

TEST_F(ReshardingDonorServiceTest, RestoreMetricsOnKBlockingWrites) {
    auto kDoneState = DonorStateEnum::kDone;
    PauseDuringStateTransitions stateTransitionsGuard{controller(), kDoneState};
    auto opCtx = makeOperationContext();
    // Only test with verification disabled since this test manually writes to the state doc to
    // force the donor to enter the "blocking-writes" state. The change streams monitor used for
    // verification is expected to get stuck waiting 'ReshardBlockingWrites' event.
    auto doc = makeStateDocument({.isAlsoRecipient = false, .performVerification = false});

    auto makeDonorCtx = [&]() {
        DonorShardContext donorCtx;
        donorCtx.setState(DonorStateEnum::kBlockingWrites);
        donorCtx.setMinFetchTimestamp(Timestamp(Date_t::now()));
        donorCtx.setBytesToClone(1);
        donorCtx.setDocumentsToClone(1);
        return donorCtx;
    };
    doc.setMutableState(makeDonorCtx());

    auto timeNow = getServiceContext()->getFastClockSource()->now();
    const auto opTimeDurationSecs = 60;
    auto commonMetadata = doc.getCommonReshardingMetadata();
    commonMetadata.setStartTime(timeNow - Seconds(opTimeDurationSecs));
    doc.setCommonReshardingMetadata(std::move(commonMetadata));

    createSourceCollection(opCtx.get(), doc);
    DonorStateMachine::insertStateDocument(opCtx.get(), doc);

    // This acquires the critical section required by resharding donor machine when it is in
    // kBlockingWrites.
    const auto critSecReason =
        BSON("command" << "resharding_donor"
                       << "collection" << doc.getSourceNss().toString_forTest());
    ShardingRecoveryService::get(opCtx.get())
        ->acquireRecoverableCriticalSectionBlockWrites(
            opCtx.get(),
            doc.getSourceNss(),
            critSecReason,
            ShardingCatalogClient::writeConcernLocalHavingUpstreamWaiter(),
            /*clearShardCatalogCache=*/true);

    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());
    notifyReshardingCommitting(opCtx.get(), *donor, doc);
    stateTransitionsGuard.wait(kDoneState);

    auto currOp =
        donor
            ->reportForCurrentOp(MongoProcessInterface::CurrentOpConnectionsMode::kExcludeIdle,
                                 MongoProcessInterface::CurrentOpSessionsMode::kExcludeIdle)
            .value();
    ASSERT_EQ(currOp.getStringField("donorState"), idl::serialize(DonorStateEnum::kBlockingWrites));
    ASSERT_GTE(currOp.getField("totalOperationTimeElapsedSecs").Long(), opTimeDurationSecs);

    stateTransitionsGuard.unset(kDoneState);
    ASSERT_OK(donor->getCompletionFuture().getNoThrow());
}

TEST_F(ReshardingDonorServiceTest, AbortWhileChangeStreamsMonitorInProgress) {
    auto opCtx = makeOperationContext();
    // This test manually writes to the state doc to force the donor to enter the "blocking-writes"
    // state. The change streams monitor used for verification is expected to get stuck waiting
    // 'ReshardBlockingWrites' event until the resharding operation is aborted.
    auto doc = makeStateDocument({.isAlsoRecipient = false, .performVerification = true});

    auto makeDonorCtx = [&]() {
        DonorShardContext donorCtx;
        donorCtx.setState(DonorStateEnum::kBlockingWrites);
        donorCtx.setMinFetchTimestamp(Timestamp(Date_t::now()));
        donorCtx.setBytesToClone(1);
        donorCtx.setDocumentsToClone(1);
        return donorCtx;
    };
    doc.setMutableState(makeDonorCtx());

    auto timeNow = getServiceContext()->getFastClockSource()->now();
    const auto opTimeDurationSecs = 60;
    auto commonMetadata = doc.getCommonReshardingMetadata();
    commonMetadata.setStartTime(timeNow - Seconds(opTimeDurationSecs));
    doc.setCommonReshardingMetadata(std::move(commonMetadata));

    createSourceCollection(opCtx.get(), doc);
    auto makeChangeStreamsMonitorCtx = [&]() {
        ChangeStreamsMonitorContext changeStreamsMonitorCtx(cloneTimestamp, /*documentsDelta=*/0);
        return changeStreamsMonitorCtx;
    };
    doc.setChangeStreamsMonitor(makeChangeStreamsMonitorCtx());

    DonorStateMachine::insertStateDocument(opCtx.get(), doc);

    // This acquires the critical section required by resharding donor machine when it is in
    // kBlockingWrites.
    ShardingRecoveryService::get(opCtx.get())
        ->acquireRecoverableCriticalSectionBlockWrites(
            opCtx.get(),
            doc.getSourceNss(),
            BSON("command" << "resharding_donor"
                           << "collection" << doc.getSourceNss().toString_forTest()),
            ShardingCatalogClient::writeConcernLocalHavingUpstreamWaiter(),
            /*clearShardCatalogCache=*/true);

    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());
    ASSERT_OK(donor->awaitChangeStreamsMonitorStarted().getNoThrow());
    donor->abort(false);
    auto status = donor->awaitChangeStreamsMonitorCompleted().getNoThrow();
    ASSERT((status == ErrorCodes::CallbackCanceled) || (status == ErrorCodes::Interrupted));

    ASSERT_OK(donor->getCompletionFuture().getNoThrow());
}

TEST_F(ReshardingDonorServiceTest, AbortAfterStepUpWithAbortReasonFromCoordinator) {
    repl::primaryOnlyServiceTestStepUpWaitForRebuildComplete.setMode(FailPoint::alwaysOn);
    for (auto& testOptions : makeAllTestOptions()) {
        LOGV2(8743302,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);

        auto removeDonorDocFailpoint = globalFailPointRegistry().find("removeDonorDocFailpoint");
        auto timesEnteredFailPoint = removeDonorDocFailpoint->setMode(FailPoint::alwaysOn);

        auto doc = makeStateDocument(testOptions);
        auto instanceId =
            BSON(ReshardingDonorDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();
        createSourceCollection(opCtx.get(), doc);
        if (testOptions.isAlsoRecipient) {
            createTemporaryReshardingCollection(opCtx.get(), doc);
        }

        DonorStateMachine::insertStateDocument(opCtx.get(), doc);
        auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        donor->abort(false);
        removeDonorDocFailpoint->waitForTimesEntered(timesEnteredFailPoint + 1);

        // Ensure the node is aborting with abortReason from coordinator.
        {
            auto persistedDonorDocument =
                getPersistedDonorDocument(opCtx.get(), doc.getReshardingUUID());
            auto state = persistedDonorDocument.getMutableState().getState();
            ASSERT_EQ(state, DonorStateEnum::kDone);

            auto abortReason = persistedDonorDocument.getMutableState().getAbortReason();
            ASSERT(abortReason);
            ASSERT_EQ(abortReason->getIntField("code"),
                      resharding::kCoordinatorAbortedError.code());
            ASSERT_EQ(abortReason->getStringField("errmsg"),
                      resharding::kCoordinatorAbortedError.reason());
        }

        stepDown();
        ASSERT_EQ(donor->getCompletionFuture().getNoThrow(),
                  ErrorCodes::InterruptedDueToReplStateChange);
        donor.reset();

        stepUp(opCtx.get());
        removeDonorDocFailpoint->waitForTimesEntered(timesEnteredFailPoint + 2);

        auto [maybeDonor, isPausedOrShutdown] =
            DonorStateMachine::lookup(opCtx.get(), _service, instanceId);
        ASSERT_TRUE(maybeDonor);
        ASSERT_FALSE(isPausedOrShutdown);
        donor = *maybeDonor;

        removeDonorDocFailpoint->setMode(FailPoint::off);
        ASSERT_OK(donor->getCompletionFuture().getNoThrow());
        checkStateDocumentRemoved(opCtx.get());
    }
}

TEST_F(ReshardingDonorServiceTest, FailoverAfterDonorErrorsPriorToObtainingTimestamp) {
    for (auto& testOptions : makeAllTestOptions()) {
        LOGV2(8743303,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = testOptions);

        std::string errMsg("Simulating an unrecoverable error for testing");
        FailPointEnableBlock failpoint("reshardingDonorFailsBeforeObtainingTimestamp",
                                       BSON("errmsg" << errMsg));

        auto doc = makeStateDocument(testOptions);
        auto instanceId =
            BSON(ReshardingDonorDocument::kReshardingUUIDFieldName << doc.getReshardingUUID());

        auto opCtx = makeOperationContext();
        DonorStateMachine::insertStateDocument(opCtx.get(), doc);
        auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

        auto localTransitionToErrorFuture = donor->awaitInBlockingWritesOrError();
        ASSERT_OK(localTransitionToErrorFuture.getNoThrow());

        stepDown();
        ASSERT_EQ(donor->getCompletionFuture().getNoThrow(),
                  ErrorCodes::InterruptedDueToReplStateChange);
        donor.reset();

        stepUp(opCtx.get());
        auto [maybeDonor, isPausedOrShutdown] =
            DonorStateMachine::lookup(opCtx.get(), _service, instanceId);
        ASSERT_TRUE(maybeDonor);
        ASSERT_FALSE(isPausedOrShutdown);
        donor = *maybeDonor;

        {
            auto persistedDonorDocument =
                getPersistedDonorDocument(opCtx.get(), doc.getReshardingUUID());
            auto state = persistedDonorDocument.getMutableState().getState();
            ASSERT_EQ(state, DonorStateEnum::kError);

            auto abortReason = persistedDonorDocument.getMutableState().getAbortReason();
            ASSERT(abortReason);
            ASSERT_EQ(abortReason->getIntField("code"), ErrorCodes::InternalError);
            ASSERT_EQ(abortReason->getStringField("errmsg"),
                      "Simulating an unrecoverable error for testing");
        }

        donor->abort(false);
        ASSERT_OK(donor->getCompletionFuture().getNoThrow());
    }
}

TEST_F(ReshardingDonorServiceTest, UnrecoverableErrorDuringPreparingToDonate) {
    externalState()->throwUnrecoverableErrorIn(DonorStateEnum::kPreparingToDonate,
                                               kRefreshCollectionPlacementInfo);

    for (auto& test : makeAllTestOptions()) {
        LOGV2(10494604,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = test);

        runUnrecoverableErrorTest(test, DonorStateEnum::kPreparingToDonate);
    }
}

TEST_F(ReshardingDonorServiceTest, UnrecoverableErrorDuringDonatingInitialData) {
    externalState()->throwUnrecoverableErrorIn(DonorStateEnum::kDonatingInitialData,
                                               kUpdateCoordinatorDocument);

    for (auto& test : makeAllTestOptions()) {
        LOGV2(12732500,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = test);

        runUnrecoverableErrorTest(test, DonorStateEnum::kDonatingInitialData);
    }
}

TEST_F(ReshardingDonorServiceTest, RetryableErrorDuringChangeStreamsMonitorTriggersRecreation) {
    TestOptions testOptions{.isAlsoRecipient = false, .performVerification = true};
    LOGV2(10903206,
          "Running case",
          "test"_attr = unittest::getTestName(),
          "testOptions"_attr = testOptions);

    auto doc = makeStateDocument(testOptions);
    auto opCtx = makeOperationContext();
    createSourceCollection(opCtx.get(), doc);

    DonorStateMachine::insertStateDocument(opCtx.get(), doc);
    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    // Fire the failpoint once with a retryable error. The monitor should clean up, recreate
    // itself from the last persisted resume token, and complete normally.
    auto fp =
        globalFailPointRegistry().find("reshardingDonorFailsUpdatingChangeStreamsMonitorProgress");
    fp->setMode(FailPoint::nTimes, 1, BSON("errorCode" << ErrorCodes::HostUnreachable));

    notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
    notifyRecipientsDoneCloning(opCtx.get(), *donor);
    notifyToStartBlockingWrites(opCtx.get(), *donor);
    awaitChangeStreamsMonitorCompleted(opCtx.get(), *donor, doc);
    notifyReshardingCommitting(opCtx.get(), *donor, doc);

    ASSERT_OK(donor->getCompletionFuture().getNoThrow());
    checkStateDocumentRemoved(opCtx.get());
}

TEST_F(ReshardingDonorServiceTest, UnrecoverableErrorDuringPreparingToBlockWrites) {
    externalState()->throwUnrecoverableErrorIn(DonorStateEnum::kPreparingToBlockWrites,
                                               kAbortUnpreparedTransactionIfNecessary);

    for (auto& test : makeAllTestOptions()) {
        LOGV2(10494605,
              "Running case",
              "test"_attr = unittest::getTestName(),
              "testOptions"_attr = test);

        runUnrecoverableErrorTest(test, DonorStateEnum::kPreparingToBlockWrites);
    }
}

TEST_F(ReshardingDonorServiceTest, OnCoordinatorStateAdvancedCascadesPromisesIdempotently) {
    auto testOptions = TestOptions{.isAlsoRecipient = false, .performVerification = false};
    auto doc = makeStateDocument(testOptions);
    auto opCtx = makeOperationContext();
    createSourceCollection(opCtx.get(), doc);
    DonorStateMachine::insertStateDocument(opCtx.get(), doc);
    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    // A single call with kBlockingWrites fulfills both _allRecipientsDoneCloning and
    // _allRecipientsDoneApplying promises. Models the step-up case where the coordinator is already
    // past kApplying.
    donor->onCoordinatorStateAdvanced(CoordinatorStateEnum::kBlockingWrites);
    ASSERT_TRUE(donor->awaitAllRecipientsDoneCloningForTest().isReady());
    ASSERT_TRUE(donor->awaitAllRecipientsDoneApplyingForTest().isReady());

    // Calling again with the same state must not throw and must not change state.
    donor->onCoordinatorStateAdvanced(CoordinatorStateEnum::kBlockingWrites);
    ASSERT_TRUE(donor->awaitAllRecipientsDoneCloningForTest().isReady());
    ASSERT_TRUE(donor->awaitAllRecipientsDoneApplyingForTest().isReady());

    // Advance to kCommitting -> fulfills _coordinatorHasDecisionPersisted -> donor completes.
    donor->onCoordinatorStateAdvanced(CoordinatorStateEnum::kCommitting);
    ASSERT_OK(donor->getCompletionFuture().getNoThrow());
    checkStateDocumentRemoved(opCtx.get());
}

MONGO_FAIL_POINT_DEFINE(failFinishOpWithWCE);

class ExternalStateForTestWCEOnRefresh : public ExternalStateForTest {
public:
    void refreshCollectionPlacementInfo(OperationContext* opCtx,
                                        const NamespaceString& sourceNss) override {
        if (MONGO_unlikely(failFinishOpWithWCE.shouldFail())) {
            failFinishOpWithWCE.pauseWhileSet(opCtx);
            uasserted(ErrorCodes::WriteConcernTimeout, "mock WCE");
        }

        uassertStatusOK(Status::OK());
    }
};

class ReshardingDonorServiceWithWCEForTest : public ReshardingDonorServiceForTest {
public:
    explicit ReshardingDonorServiceWithWCEForTest(ServiceContext* serviceContext)
        : ReshardingDonorServiceForTest(serviceContext), _serviceContext(serviceContext) {}

    std::shared_ptr<PrimaryOnlyService::Instance> constructInstance(BSONObj initialState) override {
        return std::make_shared<DonorStateMachine>(
            this,
            ReshardingDonorDocument::parse(initialState,
                                           IDLParserContext{"ReshardingDonorServiceForTest"}),
            std::make_unique<ExternalStateForTestWCEOnRefresh>(),
            _serviceContext);
    }

private:
    ServiceContext* _serviceContext;
};

class ReshardingDonorServiceTestWithWCE : public ReshardingDonorServiceTest {
public:
    std::unique_ptr<repl::PrimaryOnlyService> makeService(ServiceContext* serviceContext) override {
        return std::make_unique<ReshardingDonorServiceWithWCEForTest>(serviceContext);
    }

    void setUp() override {
        ReshardingDonorServiceTest::setUp();
    }
};

TEST_F(ReshardingDonorServiceTestWithWCE,
       RetryOnWCEAfterCriticalSectionDoesNotResetCriticalSectionTime) {
    // No need to test this with all options
    auto testOptions = makeAllTestOptions()[0];

    auto doc = makeStateDocument(testOptions);
    auto opCtx = makeOperationContext();

    createSourceCollection(opCtx.get(), doc);

    DonorStateMachine::insertStateDocument(opCtx.get(), doc);

    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());

    notifyToStartChangeStreamsMonitor(opCtx.get(), *donor, doc);
    notifyRecipientsDoneCloning(opCtx.get(), *donor);
    notifyToStartBlockingWrites(opCtx.get(), *donor);
    awaitDonorState(opCtx.get(), doc.getReshardingUUID(), DonorStateEnum::kBlockingWrites);

    // At this point we've entered the critical section. Turn on the failpoint to force a
    // WriteConcernError on the refresh that occurs after transitioning to "done".
    auto timesEntered = failFinishOpWithWCE.setMode(FailPoint::alwaysOn);

    // We'll compare the critical section elapsed time to ensure that the end time for the critical
    // section will not be reset on the retry due to the WriteConcernError. Sleep for 1 second now
    // to ensure the critical section elapsed time is greater than 0 (since nothing is really
    // happening in this unit test this would otherwise happen nearly instantaneously).
    sleepsecs(1);

    awaitChangeStreamsMonitorCompleted(opCtx.get(), *donor, doc);
    notifyReshardingCommitting(opCtx.get(), *donor, doc);
    awaitDonorState(opCtx.get(), doc.getReshardingUUID(), DonorStateEnum::kDone);

    // Wait until we're in the refresh function to ensure we've set the critical section end time.
    // Then, run currentOp and get the elapsed time.
    failFinishOpWithWCE.waitForTimesEntered(timesEntered + 1);
    auto currOp =
        donor->reportForCurrentOp(MongoProcessInterface::CurrentOpConnectionsMode::kExcludeIdle,
                                  MongoProcessInterface::CurrentOpSessionsMode::kExcludeIdle);
    auto elapsedCritSecTime = currOp->getIntField("totalCriticalSectionTimeElapsedSecs");

    // Sleep for 1 more second before turning off the failpoint and throwing the WriteConcernError.
    // This will allow us to assert that despite the extra time (the faked 1 second) that the retry
    // causes, that the critical section elapsed time remains the same.
    sleepsecs(1);
    failFinishOpWithWCE.setMode(FailPoint::off);

    // Assert the operation successfully completes despite the WriteConcernError.
    ASSERT_OK(donor->getCompletionFuture().getNoThrow());
    checkStateDocumentRemoved(opCtx.get());

    auto currOpAfterFinish =
        donor->reportForCurrentOp(MongoProcessInterface::CurrentOpConnectionsMode::kExcludeIdle,
                                  MongoProcessInterface::CurrentOpSessionsMode::kExcludeIdle);
    auto elapsedCritSecTimeAfterFinish =
        currOpAfterFinish->getIntField("totalCriticalSectionTimeElapsedSecs");

    // Assert the critical section elapsed time is unchanged even after the retry.
    ASSERT_EQ(elapsedCritSecTime, elapsedCritSecTimeAfterFinish);
}

TEST_F(ReshardingDonorServiceTest, PostValidationReadsMajorityCommittedState) {
    TestOptions testOptions{.isAlsoRecipient = false, .performVerification = false};

    auto doc = makeStateDocument(testOptions);
    auto opCtx = makeOperationContext();
    createSourceCollection(opCtx.get(), doc);
    DonorStateMachine::insertStateDocument(opCtx.get(), doc);

    // Fires when a read opens a transaction on the majority committed snapshot.
    FailPointEnableBlock majorityRead("hangBeforeMajorityReadTransactionStarted",
                                      FailPoint::ModeOptions{.mode = FailPoint::nTimes, .val = 1});

    auto donor = DonorStateMachine::getOrCreate(opCtx.get(), _service, doc.toBSON());
    notifyRecipientsDoneCloning(opCtx.get(), *donor);
    notifyToStartBlockingWrites(opCtx.get(), *donor);
    notifyReshardingCommitting(opCtx.get(), *donor, doc);

    ASSERT_OK(donor->getCompletionFuture().getNoThrow());
    checkStateDocumentRemoved(opCtx.get());

    opCtx->setDeadlineByDate(Date_t::now() + Seconds(5), ErrorCodes::ExceededTimeLimit);
    ASSERT_EQ(majorityRead.wait(opCtx.get()), 1);
}

}  // namespace
}  // namespace mongo
