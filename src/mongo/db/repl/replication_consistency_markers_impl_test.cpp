// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/replication_consistency_markers_impl.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/client.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/repl/storage_interface_impl.h"
#include "mongo/db/rss/attached_storage/attached_persistence_provider.h"
#include "mongo/db/service_context.h"
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/journal_listener.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/log_capture.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"
#include "mongo/util/uuid.h"

#include <array>
#include <memory>
#include <utility>

#include <boost/move/utility_core.hpp>
#include <fmt/format.h>

namespace mongo {
namespace {

using namespace mongo::repl;

NamespaceString kMinValidNss = NamespaceString::kDefaultMinValidNamespace;
NamespaceString kOplogTruncateAfterPointNss =
    NamespaceString::createNamespaceString_forTest("local", "replset.oplogTruncateAfterPoint");
NamespaceString kInitialSyncIdNss = NamespaceString::kDefaultInitialSyncIdNamespace;
NamespaceString kRecordIdsGroupIdNss = NamespaceString::kDefaultRecordIdsGroupIdNamespace;

/**
 * Returns min valid document.
 */
BSONObj getMinValidDocument(OperationContext* opCtx, const NamespaceString& minValidNss) {
    return writeConflictRetry(opCtx, "getMinValidDocument", minValidNss, [opCtx, minValidNss] {
        auto acq = acquireCollection(opCtx,
                                     CollectionAcquisitionRequest::fromOpCtx(
                                         opCtx, minValidNss, AcquisitionPrerequisites::kRead),
                                     MODE_IS);
        BSONObj mv;
        if (Helpers::getSingleton(opCtx, minValidNss, mv)) {
            return mv;
        }
        return mv;
    });
}

/**
 * Runs 'fn' inside a WriteUnitOfWork timestamped at 'ts' and commits it. Stands in for a fencing
 * entry's WriteUnitOfWork, which commits at the fencing entry's timestamp.
 */
template <typename F>
void inTimestampedWriteUnitOfWork(OperationContext* opCtx, Timestamp ts, F&& fn) {
    WriteUnitOfWork wuow(opCtx);
    ASSERT_OK(shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(ts));
    fn();
    wuow.commit();
}

/**
 * Returns whether the collection exists.
 */
bool collectionExists(OperationContext* opCtx, const NamespaceString& nss) {
    return acquireCollection(
               opCtx,
               CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kRead),
               MODE_IS)
        .exists();
}

class JournalListenerWithDurabilityTracking : public JournalListener {
public:
    std::unique_ptr<Token> getToken(OperationContext* opCtx) override {
        return {};
    }

    void onDurable(const Token& token) override {
        onDurableCalled = true;
    }

    bool onDurableCalled = false;
};

class ReplicationConsistencyMarkersTest : public ServiceContextMongoDTest {
protected:
    Options makeServiceContextOptions() override {
        return ServiceContextMongoDTest::makeServiceContextOptions().useJournalListener(
            std::make_unique<JournalListenerWithDurabilityTracking>());
    }

    OperationContext* getOperationContext() {
        return _opCtx.get();
    }

    StorageInterface* getStorageInterface() {
        return _storageInterface.get();
    }

    JournalListenerWithDurabilityTracking* getJournalListener() {
        return static_cast<JournalListenerWithDurabilityTracking*>(journalListener());
    }

private:
    void setUp() override {
        ServiceContextMongoDTest::setUp();
        _createOpCtx();
        auto replCoord = std::make_unique<ReplicationCoordinatorMock>(getServiceContext());
        ReplicationCoordinator::set(getServiceContext(), std::move(replCoord));
        _storageInterface = std::make_unique<StorageInterfaceImpl>();
    }

    void tearDown() override {
        _opCtx.reset(nullptr);
        _storageInterface.reset();
        ServiceContextMongoDTest::tearDown();
    }

    void _createOpCtx() {
        _opCtx = cc().makeOperationContext();
    }

    ServiceContext::UniqueOperationContext _opCtx;
    std::unique_ptr<StorageInterfaceImpl> _storageInterface;
};

// Death tests must live in their own suite: DEATH_TEST_F wraps the fixture in a different
// generated class, and Google Test requires all tests in a suite to share one fixture class.
class ReplicationConsistencyMarkersDeathTest : public ReplicationConsistencyMarkersTest {};

// The recordIdsGroupId collection is only created when the recordIdsReplicated feature flag is
// enabled, so the recordIds tests run with it on. The parameter guard is a fixture member, so it
// is active for the whole test body.
class ReplicationConsistencyMarkersRecordIdsTest : public ReplicationConsistencyMarkersTest {
protected:
    unittest::ServerParameterGuard _recordIdsReplicatedFeature{"featureFlagRecordIdsReplicated",
                                                               true};
};

class ReplicationConsistencyMarkersRecordIdsDeathTest
    : public ReplicationConsistencyMarkersDeathTest {
protected:
    unittest::ServerParameterGuard _recordIdsReplicatedFeature{"featureFlagRecordIdsReplicated",
                                                               true};
};

TEST_F(ReplicationConsistencyMarkersTest, InitialSyncFlag) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    consistencyMarkers.initializeMinValidDocument(opCtx);

    // Initial sync flag should be unset after initializing a new storage engine.
    ASSERT_FALSE(consistencyMarkers.getInitialSyncFlag(opCtx));

    // Setting initial sync flag should affect getInitialSyncFlag() result.
    consistencyMarkers.setInitialSyncFlag(opCtx);
    ASSERT_TRUE(consistencyMarkers.getInitialSyncFlag(opCtx));

    // Check min valid document using storage engine interface.
    auto minValidDocument = getMinValidDocument(opCtx, kMinValidNss);
    ASSERT_TRUE(minValidDocument.hasField(MinValidDocument::kInitialSyncFlagFieldName));
    ASSERT_TRUE(minValidDocument.getBoolField(MinValidDocument::kInitialSyncFlagFieldName));

    // Clearing initial sync flag should affect getInitialSyncFlag() result.
    consistencyMarkers.clearInitialSyncFlag(opCtx);
    ASSERT_FALSE(consistencyMarkers.getInitialSyncFlag(opCtx));
}

TEST_F(ReplicationConsistencyMarkersTest, GetMarkersAfterSettingInitialSyncFlagWorks) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    consistencyMarkers.initializeMinValidDocument(opCtx);

    // Initial sync flag should be unset after initializing a new storage engine.
    ASSERT_FALSE(consistencyMarkers.getInitialSyncFlag(opCtx));

    // Setting initial sync flag should affect getInitialSyncFlag() result.
    consistencyMarkers.setInitialSyncFlag(opCtx);
    ASSERT_TRUE(consistencyMarkers.getInitialSyncFlag(opCtx));

    ASSERT(consistencyMarkers.getAppliedThrough(opCtx).isNull());
    ASSERT(consistencyMarkers.getOplogTruncateAfterPoint(opCtx).isNull());
}

TEST_F(ReplicationConsistencyMarkersTest, ClearInitialSyncFlagResetsOplogTruncateAfterPoint) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    consistencyMarkers.initializeMinValidDocument(opCtx);

    ASSERT(consistencyMarkers.getOplogTruncateAfterPoint(opCtx).isNull());
    ASSERT_FALSE(consistencyMarkers.getInitialSyncFlag(opCtx));

    // Set the oplog truncate after point and verify it has been set correctly.
    OpTime endOpTime({Seconds(456), 0}, 1LL);
    consistencyMarkers.setOplogTruncateAfterPoint(opCtx, endOpTime.getTimestamp());
    ASSERT_EQ(consistencyMarkers.getOplogTruncateAfterPoint(opCtx), endOpTime.getTimestamp());

    // Clear the initial sync flag.
    consistencyMarkers.clearInitialSyncFlag(opCtx);
    ASSERT_FALSE(consistencyMarkers.getInitialSyncFlag(opCtx));

    // Make sure the oplog truncate after point no longer exists.
    ASSERT(consistencyMarkers.getOplogTruncateAfterPoint(opCtx).isNull());
}

TEST_F(ReplicationConsistencyMarkersTest, ReplicationConsistencyMarkers) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    consistencyMarkers.initializeMinValidDocument(opCtx);

    // MinValid boundaries should all be null after initializing a new storage engine.
    ASSERT(consistencyMarkers.getAppliedThrough(opCtx).isNull());
    ASSERT(consistencyMarkers.getOplogTruncateAfterPoint(opCtx).isNull());

    // Setting min valid boundaries should affect get*() result.
    OpTime startOpTime({Seconds(123), 0}, 1LL);
    OpTime endOpTime({Seconds(456), 0}, 1LL);
    consistencyMarkers.setAppliedThrough(opCtx, startOpTime);
    consistencyMarkers.setOplogTruncateAfterPoint(opCtx, endOpTime.getTimestamp());

    ASSERT_EQ(consistencyMarkers.getAppliedThrough(opCtx), startOpTime);
    ASSERT_EQ(consistencyMarkers.getOplogTruncateAfterPoint(opCtx), endOpTime.getTimestamp());

    // Check min valid document using storage engine interface.
    auto minValidDocument = getMinValidDocument(opCtx, kMinValidNss);
    ASSERT_TRUE(minValidDocument.hasField(MinValidDocument::kAppliedThroughFieldName));
    ASSERT_TRUE(minValidDocument[MinValidDocument::kAppliedThroughFieldName].isABSONObj());
    ASSERT_EQUALS(startOpTime,
                  unittest::assertGet(OpTime::parseFromOplogEntry(
                      minValidDocument[MinValidDocument::kAppliedThroughFieldName].Obj())));

    // Check oplog truncate after point document.
    ASSERT_EQUALS(endOpTime.getTimestamp(), consistencyMarkers.getOplogTruncateAfterPoint(opCtx));
}

TEST_F(ReplicationConsistencyMarkersTest, InitialSyncId) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();

    // Initially, initialSyncId should be unset.
    auto initialSyncIdShouldBeUnset = consistencyMarkers.getInitialSyncId(opCtx);
    ASSERT(initialSyncIdShouldBeUnset.isEmpty()) << initialSyncIdShouldBeUnset;

    // Clearing an already-clear initialSyncId should be OK.
    consistencyMarkers.clearInitialSyncId(opCtx);
    initialSyncIdShouldBeUnset = consistencyMarkers.getInitialSyncId(opCtx);
    ASSERT(initialSyncIdShouldBeUnset.isEmpty()) << initialSyncIdShouldBeUnset;

    consistencyMarkers.setInitialSyncIdIfNotSet(opCtx);
    auto firstInitialSyncIdBson = consistencyMarkers.getInitialSyncId(opCtx);
    ASSERT_FALSE(firstInitialSyncIdBson.isEmpty());
    InitialSyncIdDocument firstInitialSyncIdDoc =
        InitialSyncIdDocument::parse(firstInitialSyncIdBson, IDLParserContext("initialSyncId"));

    // Setting it twice should change nothing.
    consistencyMarkers.setInitialSyncIdIfNotSet(opCtx);
    ASSERT_BSONOBJ_EQ(firstInitialSyncIdBson, consistencyMarkers.getInitialSyncId(opCtx));

    // Clear it; should return to empty.
    consistencyMarkers.clearInitialSyncId(opCtx);
    initialSyncIdShouldBeUnset = consistencyMarkers.getInitialSyncId(opCtx);
    ASSERT(initialSyncIdShouldBeUnset.isEmpty()) << initialSyncIdShouldBeUnset;

    // Set it; it should have a different UUID.
    consistencyMarkers.setInitialSyncIdIfNotSet(opCtx);
    auto secondInitialSyncIdBson = consistencyMarkers.getInitialSyncId(opCtx);
    ASSERT_FALSE(secondInitialSyncIdBson.isEmpty());
    InitialSyncIdDocument secondInitialSyncIdDoc =
        InitialSyncIdDocument::parse(secondInitialSyncIdBson, IDLParserContext("initialSyncId"));
    ASSERT_NE(firstInitialSyncIdDoc.get_id(), secondInitialSyncIdDoc.get_id());
}

TEST_F(ReplicationConsistencyMarkersTest, RecordIdsGroupIdCollectionRequiresFeatureFlag) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();

    // With the recordIdsReplicated feature flag disabled, startup does not create the
    // recordIdsGroupId collection.
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    ASSERT_TRUE(collectionExists(opCtx, kMinValidNss));
    ASSERT_FALSE(collectionExists(opCtx, kRecordIdsGroupIdNss));
}

TEST_F(ReplicationConsistencyMarkersTest, FlagOffStartupDropsPersistedRecordIdsGroupId) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();

    // Stand in for a marker persisted by a previous flag-on lifetime. The timestamped
    // WriteUnitOfWork stands in for the fencing entry's.
    auto groupId = UUID::gen();
    OpTime foundingOpTime({Seconds(123), 4}, 1LL);
    {
        unittest::ServerParameterGuard flagOn{"featureFlagRecordIdsReplicated", true};
        ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
        inTimestampedWriteUnitOfWork(opCtx, foundingOpTime.getTimestamp(), [&] {
            consistencyMarkers.setRecordIdsGroupId(opCtx, groupId, foundingOpTime);
        });
    }
    ASSERT_TRUE(collectionExists(opCtx, kRecordIdsGroupIdNss));
    ASSERT_TRUE(consistencyMarkers.getRecordIdsGroupId(opCtx));

    // A flag-off startup drops the marker collection before joining replication: the flag-off
    // node ignores recordIds, so it must not carry membership from a previous flag-on lifetime.
    // The drop logs the stale marker it removed.
    {
        unittest::LogCaptureGuard logs;
        ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
        ASSERT_EQ(logs.countBSONContainingSubset(BSON("id" << 13822400)), 1);
        // UUID log attrs serialize through UUID::toBSON, nested under a "uuid" field.
        ASSERT_EQ(logs.countBSONContainingSubset(
                      BSON("id" << 13822400 << "attr"
                                << BSON("groupId" << BSON("uuid" << groupId) << "foundingOpTime"
                                                  << foundingOpTime.toBSON()))),
                  1);
    }
    ASSERT_FALSE(collectionExists(opCtx, kRecordIdsGroupIdNss));
    ASSERT_FALSE(consistencyMarkers.getRecordIdsGroupId(opCtx));

    // The clear is idempotent: another flag-off startup with nothing on disk is a no-op and logs
    // nothing.
    {
        unittest::LogCaptureGuard logs;
        ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
        ASSERT_EQ(logs.countBSONContainingSubset(BSON("id" << 13822400)), 0);
    }
    ASSERT_FALSE(collectionExists(opCtx, kRecordIdsGroupIdNss));
}

TEST_F(ReplicationConsistencyMarkersRecordIdsTest, RecordIdsGroupIdLifecycle) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();

    // Initially the node holds no groupId: neither the collection nor the document exist.
    ASSERT_FALSE(collectionExists(opCtx, kRecordIdsGroupIdNss));
    ASSERT_FALSE(consistencyMarkers.getRecordIdsGroupId(opCtx));

    // Startup creates the collection alongside the other internal replication collections, so
    // the collection exists on every node before any fencing entry is written or applied. The
    // collection alone does not make the node a group member.
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    ASSERT_TRUE(collectionExists(opCtx, kRecordIdsGroupIdNss));
    ASSERT_FALSE(consistencyMarkers.getRecordIdsGroupId(opCtx));

    // Creating the collections again is a no-op.
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    ASSERT_TRUE(collectionExists(opCtx, kRecordIdsGroupIdNss));

    // A fenced clear on an empty collection is a no-op that leaves the collection in place. The
    // timestamped WriteUnitOfWork stands in for the fencing entry's.
    inTimestampedWriteUnitOfWork(opCtx, Timestamp(Seconds(100), 0), [&] {
        consistencyMarkers.clearRecordIdsGroupId(
            opCtx, repl::ReplicationConsistencyMarkers::RecordIdsGroupIdClearMode::kFenced);
    });
    ASSERT_TRUE(collectionExists(opCtx, kRecordIdsGroupIdNss));
    ASSERT_FALSE(consistencyMarkers.getRecordIdsGroupId(opCtx));

    // Mint a groupId. The timestamped WriteUnitOfWork stands in for the fencing entry's, and the
    // foundingOpTime for the fencing entry's OpTime.
    auto groupId = UUID::gen();
    OpTime foundingOpTime({Seconds(123), 4}, 1LL);
    inTimestampedWriteUnitOfWork(opCtx, foundingOpTime.getTimestamp(), [&] {
        consistencyMarkers.setRecordIdsGroupId(opCtx, groupId, foundingOpTime);
    });
    auto doc = consistencyMarkers.getRecordIdsGroupId(opCtx);
    ASSERT_TRUE(doc);
    ASSERT_EQ(doc->get_id(), kRecordIdsGroupIdDocId);
    ASSERT_EQ(doc->getGroupId(), groupId);
    ASSERT_EQ(doc->getFoundingOpTime(), foundingOpTime);

    // A fenced clear deletes the document at the fencing timestamp: the node is no longer a group
    // member, but the collection stays, so a later mint needs no recreation.
    inTimestampedWriteUnitOfWork(opCtx, Timestamp(Seconds(200), 0), [&] {
        consistencyMarkers.clearRecordIdsGroupId(
            opCtx, repl::ReplicationConsistencyMarkers::RecordIdsGroupIdClearMode::kFenced);
    });
    ASSERT_TRUE(collectionExists(opCtx, kRecordIdsGroupIdNss));
    ASSERT_FALSE(consistencyMarkers.getRecordIdsGroupId(opCtx));

    // A new groupId can be minted after a fenced clear without recreating the collection.
    OpTime newFoundingOpTime({Seconds(300), 0}, 3LL);
    inTimestampedWriteUnitOfWork(opCtx, newFoundingOpTime.getTimestamp(), [&] {
        consistencyMarkers.setRecordIdsGroupId(opCtx, groupId, newFoundingOpTime);
    });
    doc = consistencyMarkers.getRecordIdsGroupId(opCtx);
    ASSERT_TRUE(doc);
    ASSERT_EQ(doc->getGroupId(), groupId);
    ASSERT_EQ(doc->getFoundingOpTime(), newFoundingOpTime);

    // An unfenced clear (the flag-off startup clear or a standalone clear) drops the collection.
    // The plain WriteUnitOfWork stands in for the one those callers open around the call.
    {
        WriteUnitOfWork wuow(opCtx);
        consistencyMarkers.clearRecordIdsGroupId(
            opCtx, repl::ReplicationConsistencyMarkers::RecordIdsGroupIdClearMode::kUnfenced);
        wuow.commit();
    }
    ASSERT_FALSE(collectionExists(opCtx, kRecordIdsGroupIdNss));
    ASSERT_FALSE(consistencyMarkers.getRecordIdsGroupId(opCtx));
}

TEST_F(ReplicationConsistencyMarkersRecordIdsTest, EnsureFastCountOnRecordIdsGroupId) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();

    // With no collection on disk (feature flag off at startup, or a persistence provider that
    // mandates replicated RecordIds), the reconcile is a no-op and does not create it.
    consistencyMarkers.ensureFastCountOnRecordIdsGroupId(opCtx);
    ASSERT_FALSE(collectionExists(opCtx, kRecordIdsGroupIdNss));

    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    ASSERT_TRUE(collectionExists(opCtx, kRecordIdsGroupIdNss));

    // A mint reverted by rollback-to-stable leaves no document but a stale count of one. The
    // reconcile resets it to zero. The wrong count stands in for the buffered fast count that a
    // shutdown-time or startup-time rollback-to-stable does not revert.
    ASSERT_OK(getStorageInterface()->setCollectionCount(opCtx, kRecordIdsGroupIdNss, 1));
    consistencyMarkers.ensureFastCountOnRecordIdsGroupId(opCtx);
    ASSERT_EQ(
        unittest::assertGet(getStorageInterface()->getCollectionCount(opCtx, kRecordIdsGroupIdNss)),
        0);

    // A clear reverted by rollback-to-stable resurrects the document but leaves a stale count of
    // zero. The reconcile resets it to one and leaves the marker untouched.
    auto groupId = UUID::gen();
    OpTime foundingOpTime({Seconds(123), 4}, 1LL);
    inTimestampedWriteUnitOfWork(opCtx, foundingOpTime.getTimestamp(), [&] {
        consistencyMarkers.setRecordIdsGroupId(opCtx, groupId, foundingOpTime);
    });
    ASSERT_OK(getStorageInterface()->setCollectionCount(opCtx, kRecordIdsGroupIdNss, 0));
    consistencyMarkers.ensureFastCountOnRecordIdsGroupId(opCtx);
    ASSERT_EQ(
        unittest::assertGet(getStorageInterface()->getCollectionCount(opCtx, kRecordIdsGroupIdNss)),
        1);
    auto doc = consistencyMarkers.getRecordIdsGroupId(opCtx);
    ASSERT_TRUE(doc);
    ASSERT_EQ(doc->getGroupId(), groupId);
    ASSERT_EQ(doc->getFoundingOpTime(), foundingOpTime);

    // A reconcile with nothing wrong is a no-op.
    consistencyMarkers.ensureFastCountOnRecordIdsGroupId(opCtx);
    ASSERT_EQ(
        unittest::assertGet(getStorageInterface()->getCollectionCount(opCtx, kRecordIdsGroupIdNss)),
        1);
}

TEST_F(ReplicationConsistencyMarkersRecordIdsTest, AdoptRecordIdsGroupIdAfterTheFoundingOpTime) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    consistencyMarkers.reloadEffectiveRecordIdsGroupId(opCtx);

    // Initial sync adopts its sync source's groupId at its initialDataTimestamp, after the
    // fencing entry that founded the group.
    auto groupId = UUID::gen();
    OpTime foundingOpTime({Seconds(123), 4}, 1LL);
    inTimestampedWriteUnitOfWork(opCtx, Timestamp(Seconds(200), 0), [&] {
        consistencyMarkers.adoptRecordIdsGroupId(opCtx, groupId, foundingOpTime);
    });
    auto doc = consistencyMarkers.getRecordIdsGroupId(opCtx);
    ASSERT_TRUE(doc);
    ASSERT_EQ(doc->getGroupId(), groupId);
    ASSERT_EQ(doc->getFoundingOpTime(), foundingOpTime);
    ASSERT_EQ((RecordIdsGroupMembership{groupId, foundingOpTime}),
              consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));
}

TEST_F(ReplicationConsistencyMarkersRecordIdsTest, EffectiveRecordIdsGroupIdCacheCoherence) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();

    // After the startup load, a groupless node is not a member.
    consistencyMarkers.reloadEffectiveRecordIdsGroupId(opCtx);
    ASSERT_FALSE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));

    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    ASSERT_FALSE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));

    auto groupId = UUID::gen();
    OpTime foundingOpTime({Seconds(123), 4}, 1LL);

    // An aborted mint leaves both the marker and the cache groupless.
    {
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(
            foundingOpTime.getTimestamp()));
        consistencyMarkers.setRecordIdsGroupId(opCtx, groupId, foundingOpTime);
        ASSERT_FALSE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));
    }
    ASSERT_FALSE(consistencyMarkers.getRecordIdsGroupId(opCtx));
    ASSERT_FALSE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));

    // A committed mint is published to the cache only at commit.
    {
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(
            foundingOpTime.getTimestamp()));
        consistencyMarkers.setRecordIdsGroupId(opCtx, groupId, foundingOpTime);
        ASSERT_FALSE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));
        wuow.commit();
    }
    auto membership = consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx);
    ASSERT_TRUE(membership);
    ASSERT_EQ(membership->groupId, groupId);
    ASSERT_EQ(membership->foundingOpTime, foundingOpTime);

    // An aborted fenced clear leaves both the marker and the cache intact.
    {
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(
            shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(Timestamp(Seconds(200), 0)));
        consistencyMarkers.clearRecordIdsGroupId(
            opCtx, repl::ReplicationConsistencyMarkers::RecordIdsGroupIdClearMode::kFenced);
        ASSERT_TRUE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));
    }
    ASSERT_TRUE(consistencyMarkers.getRecordIdsGroupId(opCtx));
    ASSERT_TRUE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));

    // A committed fenced clear is published to the cache only at commit.
    {
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(
            shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(Timestamp(Seconds(200), 0)));
        consistencyMarkers.clearRecordIdsGroupId(
            opCtx, repl::ReplicationConsistencyMarkers::RecordIdsGroupIdClearMode::kFenced);
        ASSERT_TRUE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));
        wuow.commit();
    }
    ASSERT_FALSE(consistencyMarkers.getRecordIdsGroupId(opCtx));
    ASSERT_FALSE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));

    // The cache always agrees with what a fresh load from storage produces.
    consistencyMarkers.reloadEffectiveRecordIdsGroupId(opCtx);
    ASSERT_FALSE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));
}

TEST_F(ReplicationConsistencyMarkersRecordIdsTest, UnfencedClearDropsCollection) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();

    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    consistencyMarkers.reloadEffectiveRecordIdsGroupId(opCtx);

    inTimestampedWriteUnitOfWork(opCtx, Timestamp(Seconds(123), 4), [&] {
        consistencyMarkers.setRecordIdsGroupId(opCtx, UUID::gen(), OpTime({Seconds(123), 4}, 1LL));
    });

    // An unfenced clear (the flag-off startup clear or a standalone clear) drops the collection.
    // The plain WriteUnitOfWork stands in for the one those callers open around the call.
    {
        WriteUnitOfWork wuow(opCtx);
        consistencyMarkers.clearRecordIdsGroupId(
            opCtx, repl::ReplicationConsistencyMarkers::RecordIdsGroupIdClearMode::kUnfenced);
        ASSERT_TRUE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));
        wuow.commit();
    }
    ASSERT_FALSE(collectionExists(opCtx, kRecordIdsGroupIdNss));
    ASSERT_FALSE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));
}

TEST_F(ReplicationConsistencyMarkersRecordIdsTest, EffectiveRecordIdsGroupIdLoadsPersistedMarker) {
    auto opCtx = getOperationContext();
    auto groupId = UUID::gen();
    OpTime foundingOpTime({Seconds(123), 4}, 1LL);
    {
        ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                             kMinValidNss,
                                                             kOplogTruncateAfterPointNss,
                                                             kInitialSyncIdNss,
                                                             kRecordIdsGroupIdNss);
        ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(
            shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(Timestamp(Seconds(123), 4)));
        consistencyMarkers.setRecordIdsGroupId(opCtx, groupId, foundingOpTime);
        wuow.commit();
    }

    // Simulate a restart: a fresh instance starts with an unloaded cache while the marker is
    // persisted, and the startup load picks it up.
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);

    // The fresh instance's cache is unloaded, so a read before the startup load trips the tassert
    // rather than reporting "not a member".
    ASSERT_TASSERT_CODE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx), 13843302);

    consistencyMarkers.reloadEffectiveRecordIdsGroupId(opCtx);
    auto membership = consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx);
    ASSERT_TRUE(membership);
    ASSERT_EQ(membership->groupId, groupId);
    ASSERT_EQ(membership->foundingOpTime, foundingOpTime);
}

TEST_F(ReplicationConsistencyMarkersRecordIdsTest, EffectiveRecordIdsGroupIdDoesNotReadStorage) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();
    auto groupId = UUID::gen();
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    {
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(
            shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(Timestamp(Seconds(123), 4)));
        consistencyMarkers.setRecordIdsGroupId(opCtx, groupId, OpTime({Seconds(123), 4}, 1LL));
        wuow.commit();
    }

    // Drop the marker collection behind the cache's back. If the accessor consulted storage it
    // would now report no membership; it must keep serving the cached value.
    ASSERT_OK(getStorageInterface()->dropCollection(opCtx, kRecordIdsGroupIdNss));
    ASSERT_FALSE(consistencyMarkers.getRecordIdsGroupId(opCtx));
    auto membership = consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx);
    ASSERT_TRUE(membership);
    ASSERT_EQ(membership->groupId, groupId);

    // Changes underneath the cache are only picked up by an explicit load (as rollback does after
    // recovering to the stable timestamp).
    consistencyMarkers.reloadEffectiveRecordIdsGroupId(opCtx);
    ASSERT_FALSE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));
}

TEST_F(ReplicationConsistencyMarkersRecordIdsTest, EffectiveRecordIdsGroupIdCachesNonMembership) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();

    // "Not a member" is cached too: a marker written behind the cache's back is not seen until
    // the next load.
    consistencyMarkers.reloadEffectiveRecordIdsGroupId(opCtx);
    ASSERT_FALSE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));
    auto groupId = UUID::gen();
    {
        ReplicationConsistencyMarkersImpl otherMarkers(getStorageInterface(),
                                                       kMinValidNss,
                                                       kOplogTruncateAfterPointNss,
                                                       kInitialSyncIdNss,
                                                       kRecordIdsGroupIdNss);
        ASSERT(otherMarkers.initInternalCollections(opCtx).isOK());
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(
            shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(Timestamp(Seconds(123), 4)));
        otherMarkers.setRecordIdsGroupId(opCtx, groupId, OpTime({Seconds(123), 4}, 1LL));
        wuow.commit();
    }
    ASSERT_FALSE(consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx));

    consistencyMarkers.reloadEffectiveRecordIdsGroupId(opCtx);
    auto membership = consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx);
    ASSERT_TRUE(membership);
    ASSERT_EQ(membership->groupId, groupId);
}

TEST(RecordIdsGroupMembershipTest, AppendToBSON) {
    const auto groupId = UUID::gen();
    const OpTime foundingOpTime({Seconds(123), 4}, 1LL);
    const RecordIdsGroupMembership membership{groupId, foundingOpTime};

    BSONObjBuilder bob;
    membership.appendToBSON(&bob);
    const auto obj = bob.obj();

    ASSERT_EQ(unittest::assertGet(UUID::parse(obj[RecordIdsGroupMembership::kGroupIdFieldName])),
              groupId);
    const auto foundingOpTimeElem = obj[RecordIdsGroupMembership::kFoundingOpTimeFieldName];
    ASSERT_EQ(foundingOpTimeElem.type(), BSONType::object);
    ASSERT_EQ(foundingOpTimeElem["ts"].timestamp(), foundingOpTime.getTimestamp());
    ASSERT_EQ(foundingOpTimeElem["t"].numberLong(), foundingOpTime.getTerm());
}

TEST(RecordIdsGroupMembershipTest, AppendToBSONOmitsNullFoundingOpTime) {
    // The disaggregated storage sentinel membership: all-zeros groupId, null founding OpTime.
    const RecordIdsGroupMembership sentinel{
        UUID::fromCDR(std::array<unsigned char, UUID::kNumBytes>{}), OpTime()};

    BSONObjBuilder bob;
    sentinel.appendToBSON(&bob);
    const auto obj = bob.obj();

    ASSERT_EQ(
        unittest::assertGet(UUID::parse(obj[RecordIdsGroupMembership::kGroupIdFieldName])).data(),
        (std::array<unsigned char, UUID::kNumBytes>{}));
    ASSERT_FALSE(obj.hasField(RecordIdsGroupMembership::kFoundingOpTimeFieldName));
}

TEST_F(ReplicationConsistencyMarkersRecordIdsTest, EffectiveRecordIdsGroupIdIfLoaded) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();

    // Before any load (e.g. an FTDC serverStatus sample before replication startup), the
    // if-loaded variant returns "nothing to report" where getEffectiveRecordIdsGroupId would
    // trip the load tripwire.
    ASSERT_FALSE(consistencyMarkers.getEffectiveRecordIdsGroupIdIfLoaded(opCtx));

    // Loaded and not a member.
    consistencyMarkers.reloadEffectiveRecordIdsGroupId(opCtx);
    ASSERT_FALSE(consistencyMarkers.getEffectiveRecordIdsGroupIdIfLoaded(opCtx));

    // Loaded and a member.
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    const auto groupId = UUID::gen();
    const OpTime foundingOpTime({Seconds(123), 4}, 1LL);
    inTimestampedWriteUnitOfWork(opCtx, foundingOpTime.getTimestamp(), [&] {
        consistencyMarkers.setRecordIdsGroupId(opCtx, groupId, foundingOpTime);
    });
    const auto membership = consistencyMarkers.getEffectiveRecordIdsGroupIdIfLoaded(opCtx);
    ASSERT_TRUE(membership);
    ASSERT_EQ(membership->groupId, groupId);
    ASSERT_EQ(membership->foundingOpTime, foundingOpTime);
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

class ReplicationConsistencyMarkersReplicatedRecordIdsProviderTest
    : public ReplicationConsistencyMarkersTest {
protected:
    Options makeServiceContextOptions() override {
        return ReplicationConsistencyMarkersTest::makeServiceContextOptions()
            .setPersistenceProvider(
                std::make_unique<ReplicatedRecordIdsMandatedPersistenceProvider>());
    }
};

TEST_F(ReplicationConsistencyMarkersReplicatedRecordIdsProviderTest,
       EffectiveRecordIdsGroupIdIsSentinel) {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();

    auto assertIsAllZero = [&] {
        auto membership = consistencyMarkers.getEffectiveRecordIdsGroupId(opCtx);
        ASSERT_TRUE(membership);
        ASSERT_EQ(membership->groupId.data(), (std::array<unsigned char, UUID::kNumBytes>{}));
        ASSERT_EQ(membership->foundingOpTime.getTimestamp(), Timestamp(0, 0));
        ASSERT_EQ(membership->foundingOpTime.getTerm(), OpTime::kUninitializedTerm);
    };

    // The sentinel is reported without any load: when the provider mandates replicated
    // RecordIds, the cached marker is never consulted. The if-loaded variant also reports it,
    // since it never reads the cache.
    assertIsAllZero();
    ASSERT_TRUE(consistencyMarkers.getEffectiveRecordIdsGroupIdIfLoaded(opCtx));
    consistencyMarkers.reloadEffectiveRecordIdsGroupId(opCtx);
    assertIsAllZero();

    // Startup collection creation skips the marker collection when the provider mandates
    // replicated RecordIds: membership is the fixed sentinel and no marker is ever stored.
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    ASSERT_FALSE(collectionExists(opCtx, kRecordIdsGroupIdNss));

    // Even if a marker were present, the provider mandate wins.
    ASSERT_OK(
        getStorageInterface()->createCollection(opCtx, kRecordIdsGroupIdNss, CollectionOptions()));
    {
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(
            shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(Timestamp(Seconds(123), 4)));
        consistencyMarkers.setRecordIdsGroupId(opCtx, UUID::gen(), OpTime({Seconds(123), 4}, 1LL));
        wuow.commit();
    }
    assertIsAllZero();

    // The flag-off startup clear is skipped too (this fixture runs with the flag disabled): the
    // marker collection's lifecycle is entirely unmanaged when the provider mandates replicated
    // RecordIds.
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    ASSERT_TRUE(collectionExists(opCtx, kRecordIdsGroupIdNss));
    ASSERT_TRUE(consistencyMarkers.getRecordIdsGroupId(opCtx));
    assertIsAllZero();
}

DEATH_TEST_F(ReplicationConsistencyMarkersRecordIdsDeathTest,
             SetRecordIdsGroupIdRequiresWriteUnitOfWork,
             "setRecordIdsGroupId must be called within") {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());

    // Document writes to the recordIdsGroupId collection must always be timestamped, so a write
    // outside of the fencing entry's WriteUnitOfWork is a programming error.
    consistencyMarkers.setRecordIdsGroupId(opCtx, UUID::gen(), OpTime({Seconds(123), 4}, 1LL));
}

DEATH_TEST_F(ReplicationConsistencyMarkersRecordIdsDeathTest,
             SetRecordIdsGroupIdRequiresTimestampedWriteUnitOfWork,
             "setRecordIdsGroupId must be called within a timestamped WriteUnitOfWork") {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());

    // The write must commit at the fencing entry's timestamp, so an untimestamped WriteUnitOfWork
    // is a programming error.
    WriteUnitOfWork wuow(opCtx);
    consistencyMarkers.setRecordIdsGroupId(opCtx, UUID::gen(), OpTime({Seconds(123), 4}, 1LL));
}

DEATH_TEST_F(ReplicationConsistencyMarkersRecordIdsDeathTest,
             ClearRecordIdsGroupIdRequiresWriteUnitOfWork,
             "clearRecordIdsGroupId must be called within") {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());

    // The clear rides the caller's WriteUnitOfWork (the fencing entry's, or one the unfenced
    // callers open around the call), so calling it outside of one is a programming error.
    consistencyMarkers.clearRecordIdsGroupId(
        opCtx, repl::ReplicationConsistencyMarkers::RecordIdsGroupIdClearMode::kUnfenced);
}

DEATH_TEST_F(ReplicationConsistencyMarkersRecordIdsDeathTest,
             SetRecordIdsGroupIdRejectsMismatchedTimestamp,
             "timestamped at the fencing entry's OpTime") {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());

    // The WriteUnitOfWork must be timestamped at the fencing entry's OpTime, not just any
    // timestamp.
    WriteUnitOfWork wuow(opCtx);
    ASSERT_OK(shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(Timestamp(Seconds(100), 1)));
    consistencyMarkers.setRecordIdsGroupId(opCtx, UUID::gen(), OpTime({Seconds(123), 4}, 1LL));
}

DEATH_TEST_F(ReplicationConsistencyMarkersRecordIdsDeathTest,
             SetRecordIdsGroupIdRejectsTimestampAfterTheFencingEntry,
             "timestamped at the fencing entry's OpTime") {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());

    // A mint rides on its fencing entry's WriteUnitOfWork, so a later timestamp is a programming
    // error too. Only adoption may commit after the fencing entry.
    WriteUnitOfWork wuow(opCtx);
    ASSERT_OK(shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(Timestamp(Seconds(200), 0)));
    consistencyMarkers.setRecordIdsGroupId(opCtx, UUID::gen(), OpTime({Seconds(123), 4}, 1LL));
}

DEATH_TEST_F(ReplicationConsistencyMarkersRecordIdsDeathTest,
             AdoptRecordIdsGroupIdRequiresTimestampedWriteUnitOfWork,
             "adoptRecordIdsGroupId must be called within a timestamped WriteUnitOfWork") {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());

    WriteUnitOfWork wuow(opCtx);
    consistencyMarkers.adoptRecordIdsGroupId(opCtx, UUID::gen(), OpTime({Seconds(123), 4}, 1LL));
}

DEATH_TEST_F(ReplicationConsistencyMarkersRecordIdsDeathTest,
             AdoptRecordIdsGroupIdRejectsTimestampBeforeTheFoundingOpTime,
             "timestamped at or after the group's foundingOpTime") {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());

    WriteUnitOfWork wuow(opCtx);
    ASSERT_OK(shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(Timestamp(Seconds(100), 1)));
    consistencyMarkers.adoptRecordIdsGroupId(opCtx, UUID::gen(), OpTime({Seconds(123), 4}, 1LL));
}

DEATH_TEST_F(ReplicationConsistencyMarkersRecordIdsDeathTest,
             SetRecordIdsGroupIdFailsWhenAlreadySet,
             "must not overwrite an existing recordIdsGroupId document") {
    ReplicationConsistencyMarkersImpl consistencyMarkers(getStorageInterface(),
                                                         kMinValidNss,
                                                         kOplogTruncateAfterPointNss,
                                                         kInitialSyncIdNss,
                                                         kRecordIdsGroupIdNss);
    auto opCtx = getOperationContext();
    ASSERT(consistencyMarkers.initInternalCollections(opCtx).isOK());
    {
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(
            shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(Timestamp(Seconds(123), 4)));
        consistencyMarkers.setRecordIdsGroupId(opCtx, UUID::gen(), OpTime({Seconds(123), 4}, 1LL));
        wuow.commit();
    }

    // A groupId is only ever written while groupless. Writing over an existing document would
    // silently overwrite the membership marker, so it fails instead.
    WriteUnitOfWork wuow(opCtx);
    ASSERT_OK(shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(Timestamp(Seconds(567), 8)));
    consistencyMarkers.setRecordIdsGroupId(opCtx, UUID::gen(), OpTime({Seconds(567), 8}, 1LL));
}

}  // namespace
}  // namespace mongo
