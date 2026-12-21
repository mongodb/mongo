// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/new_primary_noop.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/global_settings.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/op_observer/op_observer_impl.h"
#include "mongo/db/op_observer/op_observer_registry.h"
#include "mongo/db/op_observer/operation_logger_impl.h"
#include "mongo/db/repl/member_state.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_interface_local.h"
#include "mongo/db/repl/replication_consistency_markers_impl.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/repl/storage_interface_impl.h"
#include "mongo/db/rss/attached_storage/attached_persistence_provider.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/uuid.h"

#include <memory>
#include <vector>

namespace mongo {
namespace repl {
namespace {

const NamespaceString kRecordIdsGroupIdNss = NamespaceString::kDefaultRecordIdsGroupIdNamespace;

class NewPrimaryNoopTest : public ServiceContextMongoDTest {
protected:
    // Run the storage engine as a replica set member. As a standalone, every local table is
    // logged, so the groupId marker would not be the timestamped, rollback-to-stable-revertible
    // table it is in a replica set, and its timestamping would be untestable.
    Options makeServiceContextOptions() override {
        return ServiceContextMongoDTest::makeServiceContextOptions().useReplSettings(true);
    }

    void setUp() override {
        ServiceContextMongoDTest::setUp();
        auto service = getServiceContext();
        _opCtx = cc().makeOperationContext();

        ReplicationCoordinator::set(
            service,
            std::make_unique<ReplicationCoordinatorMock>(service, getGlobalReplSettings()));
        ASSERT_OK(ReplicationCoordinator::get(service)->setFollowerMode(MemberState::RS_PRIMARY));
        createOplog(opCtx());

        auto* registry = dynamic_cast<OpObserverRegistry*>(service->getOpObserver());
        invariant(registry);
        registry->addObserver(
            std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));

        _storageInterface = std::make_unique<StorageInterfaceImpl>();
        _consistencyMarkers = makeConsistencyMarkers();
        // As at startup, before replication starts. This creates the groupId collection only when
        // the feature flag is enabled and the persistence provider does not mandate replicated
        // RecordIds.
        ASSERT_OK(_consistencyMarkers->initInternalCollections(opCtx()));
        _consistencyMarkers->reloadEffectiveRecordIdsGroupId(opCtx());
    }

    void tearDown() override {
        _consistencyMarkers.reset();
        _storageInterface.reset();
        _opCtx.reset();
        ServiceContextMongoDTest::tearDown();
    }

    std::unique_ptr<ReplicationConsistencyMarkersImpl> makeConsistencyMarkers() {
        return std::make_unique<ReplicationConsistencyMarkersImpl>(
            _storageInterface.get(),
            NamespaceString::kDefaultMinValidNamespace,
            NamespaceString::kDefaultOplogTruncateAfterPointNamespace,
            NamespaceString::kDefaultInitialSyncIdNamespace,
            kRecordIdsGroupIdNss);
    }

    OperationContext* opCtx() {
        return _opCtx.get();
    }

    ReplicationConsistencyMarkersImpl* consistencyMarkers() {
        return _consistencyMarkers.get();
    }

    StorageInterface* storageInterface() {
        return _storageInterface.get();
    }

    OpTime stepUp() {
        return stepUp(consistencyMarkers());
    }

    /**
     * Writes the new-primary no-op and returns the OpTime of the oplog entry it wrote.
     */
    OpTime stepUp(ReplicationConsistencyMarkers* markers) {
        writeNewPrimaryNoopAndPossiblyMintGroupId(opCtx(), markers);
        return getOplogEntries().back().getOpTime();
    }

    /**
     * Returns every entry in the oplog, oldest first.
     */
    std::vector<OplogEntry> getOplogEntries() {
        std::vector<OplogEntry> entries;
        OplogInterfaceLocal oplogInterface(opCtx());
        auto it = oplogInterface.makeIterator();
        while (true) {
            auto next = it->next();
            if (next.getStatus() == ErrorCodes::CollectionIsEmpty) {
                break;
            }
            entries.insert(entries.begin(),
                           unittest::assertGet(OplogEntry::parse(next.getValue().first)));
        }
        return entries;
    }

    OplogEntry getSingleOplogEntry() {
        auto entries = getOplogEntries();
        ASSERT_EQ(entries.size(), 1U);
        return entries.front();
    }

    bool recordIdsGroupIdCollectionExists() {
        return CollectionCatalog::get(opCtx())->lookupCollectionByNamespace(
                   opCtx(), kRecordIdsGroupIdNss) != nullptr;
    }

    /**
     * Returns the first record of 'nss' as of 'ts', reading the record store directly so that the
     * read honors the provided timestamp.
     */
    boost::optional<BSONObj> findFirstRecordAt(const NamespaceString& nss, Timestamp ts) {
        ReadSourceScope readSourceScope(opCtx(), RecoveryUnit::ReadSource::kProvided, ts);
        auto coll = acquireCollection(
            opCtx(),
            CollectionAcquisitionRequest::fromOpCtx(opCtx(), nss, AcquisitionPrerequisites::kRead),
            MODE_IS);
        ASSERT_TRUE(coll.exists());
        auto cursor = coll.getCollectionPtr()->getRecordStore()->getCursor(
            opCtx(), *shard_role_details::getRecoveryUnit(opCtx()));
        auto record = cursor->next();
        if (!record) {
            return boost::none;
        }
        return record->data.toBson().getOwned();
    }

    /**
     * A groupless primary's no-op is exactly today's, and the node is left groupless.
     */
    void expectBareNoopAndNoMint() {
        auto entry = getSingleOplogEntry();
        ASSERT_TRUE(entry.isNewPrimaryNoop());
        EXPECT_THAT(entry.getObject(), unittest::match::BSONObjEQ(BSON("msg" << "new primary")));
        EXPECT_FALSE(entry.getNewPrimaryRecordIdsGroup());
        EXPECT_FALSE(consistencyMarkers()->getRecordIdsGroupId(opCtx()));
    }

    void setFCV(multiversion::FeatureCompatibilityVersion version) {
        serverGlobalParams.mutableFCV.setVersion(version);
    }

    unittest::ServerParameterGuard _featureFlag{"featureFlagRecordIdsReplicated", true};

private:
    ServiceContext::UniqueOperationContext _opCtx;
    std::unique_ptr<StorageInterfaceImpl> _storageInterface;
    std::unique_ptr<ReplicationConsistencyMarkersImpl> _consistencyMarkers;
};

TEST_F(NewPrimaryNoopTest, MintsOnFirstElection) {
    ASSERT_FALSE(consistencyMarkers()->getEffectiveRecordIdsGroupId(opCtx()));

    const auto noopOpTime = stepUp();

    // The no-op announces the minted group, founded at the no-op's own OpTime.
    auto entry = getSingleOplogEntry();
    ASSERT_TRUE(entry.isNewPrimaryNoop());
    auto announced = entry.getNewPrimaryRecordIdsGroup();
    ASSERT_TRUE(announced);
    EXPECT_EQ(announced->foundingOpTime, noopOpTime);

    // The persisted marker and the cached membership match the announcement.
    auto doc = consistencyMarkers()->getRecordIdsGroupId(opCtx());
    ASSERT_TRUE(doc);
    EXPECT_EQ(doc->getGroupId(), announced->groupId);
    EXPECT_EQ(doc->getFoundingOpTime(), noopOpTime);
    EXPECT_EQ(consistencyMarkers()->getEffectiveRecordIdsGroupId(opCtx()), *announced);

    // The no-op itself is only visible from its own timestamp, which shows the reads below do
    // honor the provided timestamp.
    const auto noopTs = noopOpTime.getTimestamp();
    const Timestamp beforeNoopTs(noopTs.asULL() - 1);
    EXPECT_FALSE(findFirstRecordAt(NamespaceString::kRsOplogNamespace, beforeNoopTs));
    EXPECT_TRUE(findFirstRecordAt(NamespaceString::kRsOplogNamespace, noopTs));

    // The marker write is timestamped with, and only visible from, the no-op's timestamp, so that
    // rollback-to-stable reverts it together with the no-op.
    EXPECT_FALSE(findFirstRecordAt(kRecordIdsGroupIdNss, beforeNoopTs));
    EXPECT_TRUE(findFirstRecordAt(kRecordIdsGroupIdNss, noopTs));
}

TEST_F(NewPrimaryNoopTest, MintsAgainAfterAFencedClear) {
    const auto firstNoopOpTime = stepUp();
    const auto first = consistencyMarkers()->getEffectiveRecordIdsGroupId(opCtx());
    ASSERT_TRUE(first);

    // A fenced clear (e.g. applying a mismatched new-primary no-op as a secondary) deletes the
    // marker document at the fencing entry's timestamp and leaves the collection in place.
    Timestamp clearTs;
    {
        AutoGetOplogFastPath oplogWrite(opCtx(), OplogAccessMode::kWrite);
        WriteUnitOfWork wuow(opCtx());
        clearTs = getNextOpTime(opCtx()).getTimestamp();
        ASSERT_OK(shard_role_details::getRecoveryUnit(opCtx())->setTimestamp(clearTs));
        consistencyMarkers()->clearRecordIdsGroupId(
            opCtx(), ReplicationConsistencyMarkers::RecordIdsGroupIdClearMode::kFenced);
        wuow.commit();
    }
    ASSERT_TRUE(recordIdsGroupIdCollectionExists());
    ASSERT_FALSE(consistencyMarkers()->getRecordIdsGroupId(opCtx()));
    ASSERT_FALSE(consistencyMarkers()->getEffectiveRecordIdsGroupId(opCtx()));

    // The node is groupless, so its next election mints a new group into the same collection.
    const auto secondNoopOpTime = stepUp();
    EXPECT_LT(clearTs, secondNoopOpTime.getTimestamp());

    auto entries = getOplogEntries();
    ASSERT_EQ(entries.size(), 2U);
    EXPECT_EQ(entries[0].getNewPrimaryRecordIdsGroup(), first);
    auto announced = entries[1].getNewPrimaryRecordIdsGroup();
    ASSERT_TRUE(announced);
    EXPECT_NE(announced->groupId, first->groupId);
    EXPECT_EQ(announced->foundingOpTime, secondNoopOpTime);
    auto doc = consistencyMarkers()->getRecordIdsGroupId(opCtx());
    ASSERT_TRUE(doc);
    EXPECT_EQ(doc->getGroupId(), announced->groupId);
    EXPECT_EQ(doc->getFoundingOpTime(), secondNoopOpTime);
    EXPECT_EQ(consistencyMarkers()->getEffectiveRecordIdsGroupId(opCtx()), *announced);

    // Each groupId is visible exactly over its own timestamp range.
    EXPECT_EQ(UUID::parse(findFirstRecordAt(kRecordIdsGroupIdNss, firstNoopOpTime.getTimestamp())
                              .value()["groupId"])
                  .getValue(),
              first->groupId);
    EXPECT_FALSE(findFirstRecordAt(kRecordIdsGroupIdNss, clearTs));
    EXPECT_EQ(UUID::parse(findFirstRecordAt(kRecordIdsGroupIdNss, secondNoopOpTime.getTimestamp())
                              .value()["groupId"])
                  .getValue(),
              announced->groupId);
}

TEST_F(NewPrimaryNoopTest, ReannouncesHeldGroupIdOnSubsequentElections) {
    const auto firstNoopOpTime = stepUp();
    const auto minted = consistencyMarkers()->getEffectiveRecordIdsGroupId(opCtx());
    ASSERT_TRUE(minted);

    // A primary that already holds a groupId re-announces the stored pair, not the new no-op's
    // OpTime, and does not rewrite the marker (setRecordIdsGroupId would invariant if it tried).
    const auto secondNoopOpTime = stepUp();
    const auto thirdNoopOpTime = stepUp();
    EXPECT_LT(firstNoopOpTime, secondNoopOpTime);
    EXPECT_LT(secondNoopOpTime, thirdNoopOpTime);

    auto entries = getOplogEntries();
    EXPECT_EQ(entries.size(), 3U);
    for (const auto& entry : entries) {
        ASSERT_TRUE(entry.isNewPrimaryNoop());
        EXPECT_EQ(entry.getNewPrimaryRecordIdsGroup(), minted);
    }

    auto doc = consistencyMarkers()->getRecordIdsGroupId(opCtx());
    ASSERT_TRUE(doc);
    EXPECT_EQ(doc->getGroupId(), minted->groupId);
    EXPECT_EQ(doc->getFoundingOpTime(), firstNoopOpTime);
    EXPECT_EQ(consistencyMarkers()->getEffectiveRecordIdsGroupId(opCtx()), minted);
}

TEST_F(NewPrimaryNoopTest, ReannouncesGroupIdPersistedBeforeRestart) {
    // A groupId persisted by an earlier process lifetime is loaded at startup and re-announced.
    const auto groupId = UUID::gen();
    const OpTime foundingOpTime({Seconds(1), 1}, 1LL);
    {
        WriteUnitOfWork wuow(opCtx());
        ASSERT_OK(shard_role_details::getRecoveryUnit(opCtx())->setTimestamp(
            foundingOpTime.getTimestamp()));
        consistencyMarkers()->setRecordIdsGroupId(opCtx(), groupId, foundingOpTime);
        wuow.commit();
    }
    auto restarted = makeConsistencyMarkers();
    restarted->reloadEffectiveRecordIdsGroupId(opCtx());

    stepUp(restarted.get());

    auto announced = getSingleOplogEntry().getNewPrimaryRecordIdsGroup();
    ASSERT_TRUE(announced);
    EXPECT_EQ(announced->groupId, groupId);
    EXPECT_EQ(announced->foundingOpTime, foundingOpTime);
}

/**
 * The feature flag is off for the whole process lifetime, so startup does not create the groupId
 * collection.
 */
class NewPrimaryNoopFlagOffTest : public NewPrimaryNoopTest {
protected:
    // Constructed after the base fixture's guard, so it wins for setUp() and the test body.
    unittest::ServerParameterGuard _featureFlagOff{"featureFlagRecordIdsReplicated", false};
};

TEST_F(NewPrimaryNoopFlagOffTest, NoMintWhenFeatureFlagIsOff) {
    stepUp();
    expectBareNoopAndNoMint();
    EXPECT_FALSE(consistencyMarkers()->getEffectiveRecordIdsGroupId(opCtx()));
    EXPECT_FALSE(recordIdsGroupIdCollectionExists());
}

TEST_F(NewPrimaryNoopTest, NoMintBelowLatestFCV) {
    // (Generic FCV reference): This FCV reference should exist across LTS binary versions.
    setFCV(multiversion::GenericFCV::kLastLTS);
    ON_BLOCK_EXIT([&] { setFCV(multiversion::GenericFCV::kLatest); });

    stepUp();
    expectBareNoopAndNoMint();
    EXPECT_FALSE(consistencyMarkers()->getEffectiveRecordIdsGroupId(opCtx()));
    // The flag is on, so startup created the collection; it is just left empty.
    EXPECT_TRUE(recordIdsGroupIdCollectionExists());
}

TEST_F(NewPrimaryNoopTest, NoMintWhileUpgradingFCV) {
    // An election in the middle of an FCV upgrade does not mint: the group is founded when the
    // upgrade completes instead.
    // (Generic FCV reference): This FCV reference should exist across LTS binary versions.
    setFCV(multiversion::GenericFCV::kUpgradingFromLastLTSToLatest);
    ON_BLOCK_EXIT([&] { setFCV(multiversion::GenericFCV::kLatest); });

    stepUp();
    expectBareNoopAndNoMint();
    EXPECT_FALSE(consistencyMarkers()->getEffectiveRecordIdsGroupId(opCtx()));
}

TEST_F(NewPrimaryNoopTest, WriteConflictAfterTheMarkerInsertRetriesTheWholeMint) {
    OpTime noopOpTime;
    {
        FailPointEnableBlock fp("throwWriteConflictAfterMintingRecordIdsGroupId",
                                FailPoint::ModeOptions{.mode = FailPoint::nTimes, .val = 1});
        // The retry re-reserves a slot and re-runs setRecordIdsGroupId. The aborted attempt's
        // marker insert rolled back, so the retry's "must not overwrite" check sees an empty
        // collection, and the aborted attempt's onCommit never published to the cache.
        noopOpTime = stepUp();
        EXPECT_EQ(fp.wait(), 1);
    }

    auto announced = getSingleOplogEntry().getNewPrimaryRecordIdsGroup();
    ASSERT_TRUE(announced);
    EXPECT_EQ(announced->foundingOpTime, noopOpTime);
    auto doc = consistencyMarkers()->getRecordIdsGroupId(opCtx());
    ASSERT_TRUE(doc);
    EXPECT_EQ(doc->getGroupId(), announced->groupId);
    EXPECT_EQ(doc->getFoundingOpTime(), noopOpTime);
    EXPECT_EQ(consistencyMarkers()->getEffectiveRecordIdsGroupId(opCtx()), *announced);
}

/**
 * Attached storage in every respect except that it mandates replicated RecordIds.
 */
class ReplicatedRecordIdsMandatedPersistenceProvider : public rss::AttachedPersistenceProvider {
public:
    bool shouldUseReplicatedRecordIds() const override {
        return true;
    }
};

class NewPrimaryNoopReplicatedRecordIdsMandatedTest : public NewPrimaryNoopTest {
protected:
    Options makeServiceContextOptions() override {
        return NewPrimaryNoopTest::makeServiceContextOptions().setPersistenceProvider(
            std::make_unique<ReplicatedRecordIdsMandatedPersistenceProvider>());
    }
};

TEST_F(NewPrimaryNoopReplicatedRecordIdsMandatedTest, NeverMintsCreatesOrAnnounces) {
    // The effective membership is the provider sentinel, but it is never announced.
    ASSERT_TRUE(consistencyMarkers()->getEffectiveRecordIdsGroupId(opCtx()));

    // Across repeated elections: every no-op is the bare one, and neither startup nor the
    // elections create the groupId collection or document.
    std::vector<OpTime> noopOpTimes{stepUp(), stepUp(), stepUp()};

    auto entries = getOplogEntries();
    ASSERT_EQ(entries.size(), noopOpTimes.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        EXPECT_EQ(entries[i].getOpTime(), noopOpTimes[i]);
        ASSERT_TRUE(entries[i].isNewPrimaryNoop());
        EXPECT_THAT(entries[i].getObject(),
                    unittest::match::BSONObjEQ(BSON("msg" << "new primary")));
        EXPECT_FALSE(entries[i].getNewPrimaryRecordIdsGroup());
    }
    EXPECT_FALSE(recordIdsGroupIdCollectionExists());
    EXPECT_FALSE(consistencyMarkers()->getRecordIdsGroupId(opCtx()));
}

// -------- The announced fields in the no-op object --------

OplogEntry makeNoop(const BSONObj& o) {
    BSONObjBuilder bob;
    bob.appendElements(OpTime({Seconds(10), 1}, 1LL).toBSON());
    bob.append("v", OplogEntry::kOplogVersion);
    bob.append("op", "n");
    bob.append("ns", "");
    bob.append("wall", Date_t());
    bob.append("o", o);
    return unittest::assertGet(OplogEntry::parse(bob.obj()));
}

TEST(NewPrimaryNoopObjectTest, GrouplessPrimaryAnnouncesNothing) {
    const auto o = makeNewPrimaryNoopObject(boost::none);
    EXPECT_THAT(o, unittest::match::BSONObjEQ(BSON("msg" << "new primary")));

    auto entry = makeNoop(o);
    ASSERT_TRUE(entry.isNewPrimaryNoop());
    EXPECT_FALSE(entry.getNewPrimaryRecordIdsGroup());
}

TEST(NewPrimaryNoopObjectTest, AnnouncedGroupRoundTrips) {
    const RecordIdsGroupMembership group{UUID::gen(), OpTime({Seconds(10), 1}, 3LL)};
    const auto o = makeNewPrimaryNoopObject(group);
    EXPECT_EQ(o.getStringField("msg"), "new primary");
    const auto announced = o["recordIdsGroup"].Obj();
    EXPECT_EQ(UUID::parse(announced["groupId"]).getValue(), group.groupId);
    EXPECT_EQ(OpTime::parse(announced["foundingOpTime"].Obj()), group.foundingOpTime);

    // The extra fields do not hide the entry from the existing new-primary no-op predicate, which
    // the oplog applier batcher relies on to split batches.
    auto entry = makeNoop(o);
    ASSERT_TRUE(entry.isNewPrimaryNoop());
    EXPECT_EQ(entry.getNewPrimaryRecordIdsGroup(), group);
}

}  // namespace
}  // namespace repl
}  // namespace mongo
