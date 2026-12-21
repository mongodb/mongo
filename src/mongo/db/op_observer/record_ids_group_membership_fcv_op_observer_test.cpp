// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/op_observer/record_ids_group_membership_fcv_op_observer.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/client.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/feature_compatibility_version_parser.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/op_observer/op_observer_registry.h"
#include "mongo/db/repl/member_state.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/repl_settings.h"
#include "mongo/db/repl/replication_consistency_markers_impl.h"
#include "mongo/db/repl/replication_consistency_markers_mock.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/repl/replication_process.h"
#include "mongo/db/repl/replication_recovery_mock.h"
#include "mongo/db/repl/storage_interface_impl.h"
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/create_collection.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/uuid.h"
#include "mongo/util/version/releases.h"

namespace mongo {
namespace {

/**
 * Drives RecordIdsGroupMembershipFcvOpObserver with FCV document writes against a mocked
 * ReplicationProcess, so the clearing decision can be checked without running setFCV.
 */
class RecordIdsGroupMembershipFcvOpObserverTest : public ServiceContextMongoDTest {
protected:
    void setUp() override {
        ServiceContextMongoDTest::setUp();
        auto service = getServiceContext();
        _opCtx = cc().makeOperationContext();

        repl::StorageInterface::set(service, std::make_unique<repl::StorageInterfaceImpl>());
        repl::ReplSettings settings;
        settings.setReplSetString("mySet/node1:12345");
        repl::ReplicationCoordinator::set(
            service, std::make_unique<repl::ReplicationCoordinatorMock>(service, settings));
        ASSERT_OK(repl::ReplicationCoordinator::get(service)->setFollowerMode(
            repl::MemberState::RS_PRIMARY));
        repl::createOplog(_opCtx.get());

        auto markers = std::make_unique<repl::ReplicationConsistencyMarkersMock>();
        _markers = markers.get();
        repl::ReplicationProcess::set(service,
                                      std::make_unique<repl::ReplicationProcess>(
                                          repl::StorageInterface::get(service),
                                          std::move(markers),
                                          std::make_unique<repl::ReplicationRecoveryMock>()));

        uassertStatusOK(createCollection(
            _opCtx.get(), CreateCommand(NamespaceString::kServerConfigurationNamespace)));
    }

    void tearDown() override {
        _opCtx.reset();
        ServiceContextMongoDTest::tearDown();
    }

    OperationContext* opCtx() {
        return _opCtx.get();
    }

    repl::ReplicationConsistencyMarkersMock* markers() {
        return _markers;
    }

    /**
     * Makes this node a group member, as a founding would have.
     */
    void seedMembership() {
        markers()->setRecordIdsGroupId(opCtx(), UUID::gen(), repl::OpTime(Timestamp(50, 1), 1));
        ASSERT_TRUE(markers()->getEffectiveRecordIdsGroupId(opCtx()));
    }

    /**
     * An FCV document for a steady 'version', or for the transition from 'version' towards
     * 'target' when given. Downgrade transitions carry 'previousVersion', as the parser requires.
     */
    static BSONObj fcvDocument(
        multiversion::FeatureCompatibilityVersion version,
        boost::optional<multiversion::FeatureCompatibilityVersion> target = boost::none) {
        BSONObjBuilder bob;
        bob.append("_id", multiversion::kParameterName);
        if (target && *target < version) {
            // Downgrading: the document's 'version' is already the target.
            bob.append("version", multiversion::toString(*target));
            bob.append("targetVersion", multiversion::toString(*target));
            bob.append("previousVersion", multiversion::toString(version));
            return bob.obj();
        }
        bob.append("version", multiversion::toString(version));
        if (target) {
            bob.append("targetVersion", multiversion::toString(*target));
        }
        return bob.obj();
    }

    /**
     * Feeds one FCV document update to the observer, inside a WriteUnitOfWork as the registry
     * would.
     */
    void observeFcvUpdate(const BSONObj& newDoc) {
        auto coll = acquireCollection(
            opCtx(),
            CollectionAcquisitionRequest(NamespaceString::kServerConfigurationNamespace,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx()),
                                         AcquisitionPrerequisites::kWrite),
            MODE_IX);
        WriteUnitOfWork wuow(opCtx());
        CollectionUpdateArgs updateArgs{BSONObj()};
        updateArgs.updatedDoc = newDoc;
        updateArgs.update = BSON("$set" << newDoc);
        updateArgs.criteria = BSON("_id" << multiversion::kParameterName);
        OplogUpdateEntryArgs args(&updateArgs, coll.getCollectionPtr());
        OpStateAccumulator accumulator;
        _observer.onUpdate(opCtx(), args, &accumulator);
        wuow.commit();
    }

private:
    ServiceContext::UniqueOperationContext _opCtx;
    repl::ReplicationConsistencyMarkersMock* _markers;
    RecordIdsGroupMembershipFcvOpObserver _observer;
};

// (Generic FCV reference): these tests drive transitions between the generic aliases.
const auto kLatest = multiversion::GenericFCV::kLatest;
const auto kLastLTS = multiversion::GenericFCV::kLastLTS;

TEST_F(RecordIdsGroupMembershipFcvOpObserverTest, DowngradeStartClearsMembershipOnPrimary) {
    unittest::ServerParameterGuard flag("featureFlagRecordIdsReplicated", true);
    seedMembership();

    observeFcvUpdate(fcvDocument(kLatest, kLastLTS));
    ASSERT_FALSE(markers()->getEffectiveRecordIdsGroupId(opCtx()));
}

TEST_F(RecordIdsGroupMembershipFcvOpObserverTest, DowngradeStartClearsMembershipWhenApplied) {
    unittest::ServerParameterGuard flag("featureFlagRecordIdsReplicated", true);
    seedMembership();

    // Secondaries apply the entry with replicated writes off and clear all the same.
    repl::UnreplicatedWritesBlock unreplicated(opCtx());
    observeFcvUpdate(fcvDocument(kLatest, kLastLTS));
    ASSERT_FALSE(markers()->getEffectiveRecordIdsGroupId(opCtx()));
}

TEST_F(RecordIdsGroupMembershipFcvOpObserverTest, DowngradeStartOnGrouplessNodeIsANoop) {
    unittest::ServerParameterGuard flag("featureFlagRecordIdsReplicated", true);
    ASSERT_FALSE(markers()->getEffectiveRecordIdsGroupId(opCtx()));

    observeFcvUpdate(fcvDocument(kLatest, kLastLTS));
    ASSERT_FALSE(markers()->getEffectiveRecordIdsGroupId(opCtx()));
}

TEST_F(RecordIdsGroupMembershipFcvOpObserverTest, DowngradeCompletionDoesNotClear) {
    unittest::ServerParameterGuard flag("featureFlagRecordIdsReplicated", true);
    seedMembership();

    // The clear belongs to the downgrade's first transitional write, not to the steady write
    // that completes it.
    observeFcvUpdate(fcvDocument(kLastLTS));
    ASSERT_TRUE(markers()->getEffectiveRecordIdsGroupId(opCtx()));
}

TEST_F(RecordIdsGroupMembershipFcvOpObserverTest, UpgradeStartDoesNotClear) {
    unittest::ServerParameterGuard flag("featureFlagRecordIdsReplicated", true);
    seedMembership();

    observeFcvUpdate(fcvDocument(kLastLTS, kLatest));
    ASSERT_TRUE(markers()->getEffectiveRecordIdsGroupId(opCtx()));
}

TEST_F(RecordIdsGroupMembershipFcvOpObserverTest, UpgradeCompletionDoesNotClear) {
    unittest::ServerParameterGuard flag("featureFlagRecordIdsReplicated", true);
    seedMembership();

    observeFcvUpdate(fcvDocument(kLatest));
    ASSERT_TRUE(markers()->getEffectiveRecordIdsGroupId(opCtx()));
}

TEST_F(RecordIdsGroupMembershipFcvOpObserverTest, FlagOffDoesNotClear) {
    unittest::ServerParameterGuard flag("featureFlagRecordIdsReplicated", false);
    seedMembership();

    // With the flag off no FCV transition crosses the gate, so the observer adds no behavior.
    observeFcvUpdate(fcvDocument(kLatest, kLastLTS));
    ASSERT_TRUE(markers()->getEffectiveRecordIdsGroupId(opCtx()));
}

TEST_F(RecordIdsGroupMembershipFcvOpObserverTest, OtherServerConfigurationDocumentsAreIgnored) {
    unittest::ServerParameterGuard flag("featureFlagRecordIdsReplicated", true);
    seedMembership();

    observeFcvUpdate(BSON("_id" << "shardIdentity" << "version" << "x"));
    ASSERT_TRUE(markers()->getEffectiveRecordIdsGroupId(opCtx()));
}

TEST_F(RecordIdsGroupMembershipFcvOpObserverTest, DowngradeStartClearOnPrimaryIsFenced) {
    unittest::ServerParameterGuard flag("featureFlagRecordIdsReplicated", true);
    auto service = getServiceContext();

    // Install the real markers so the clear performs its storage write instead of a mock. The
    // mock cannot express the distinction this test locks in: on a primary's replicated write
    // the fencing entry's WriteUnitOfWork is untimestamped while op observers run, and the clear
    // must still take the fenced shape. When it wrongly took the drop shape, the nested
    // onDropCollection observer call tripped the ReservedTimes recursion invariant and crashed
    // the primary.
    auto realMarkers = std::make_unique<repl::ReplicationConsistencyMarkersImpl>(
        repl::StorageInterface::get(service));
    auto* realMarkersPtr = realMarkers.get();
    repl::ReplicationProcess::set(service,
                                  std::make_unique<repl::ReplicationProcess>(
                                      repl::StorageInterface::get(service),
                                      std::move(realMarkers),
                                      std::make_unique<repl::ReplicationRecoveryMock>()));
    ASSERT_OK(realMarkersPtr->initInternalCollections(opCtx()));

    // Mint membership the way a fencing entry would: inside a WriteUnitOfWork timestamped at the
    // founding OpTime.
    const repl::OpTime foundingOpTime{Timestamp(50, 1), 1};
    {
        WriteUnitOfWork wuow(opCtx());
        ASSERT_OK(shard_role_details::getRecoveryUnit(opCtx())->setTimestamp(
            foundingOpTime.getTimestamp()));
        realMarkersPtr->setRecordIdsGroupId(opCtx(), UUID::gen(), foundingOpTime);
        wuow.commit();
    }
    ASSERT_TRUE(realMarkersPtr->getEffectiveRecordIdsGroupId(opCtx()));

    // Register the observer with the registry, as mongod_main does, so that the FCV document
    // write below runs the clear inside the registry's ReservedTimes scope.
    auto* registry = dynamic_cast<OpObserverRegistry*>(service->getOpObserver());
    ASSERT_TRUE(registry);
    registry->addObserver(std::make_unique<RecordIdsGroupMembershipFcvOpObserver>());

    // Write the transitional downgrade document through the client write path, as setFCV does on
    // a primary.
    DBDirectClient client(opCtx());
    client.insert(NamespaceString::kServerConfigurationNamespace, fcvDocument(kLatest));
    client.update(NamespaceString::kServerConfigurationNamespace,
                  BSON("_id" << multiversion::kParameterName),
                  fcvDocument(kLatest, kLastLTS));

    // The membership is cleared and the collection is left in place for a later mint.
    ASSERT_FALSE(realMarkersPtr->getEffectiveRecordIdsGroupId(opCtx()));
    ASSERT_TRUE(acquireCollection(opCtx(),
                                  CollectionAcquisitionRequest::fromOpCtx(
                                      opCtx(),
                                      NamespaceString::kDefaultRecordIdsGroupIdNamespace,
                                      AcquisitionPrerequisites::kRead),
                                  MODE_IS)
                    .exists());
}

}  // namespace
}  // namespace mongo
