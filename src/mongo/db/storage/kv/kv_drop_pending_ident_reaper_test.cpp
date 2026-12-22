// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/storage/kv/kv_drop_pending_ident_reaper.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/db/client.h"
#include "mongo/db/op_observer/op_observer_noop.h"
#include "mongo/db/repl/intent_registry.h"
#include "mongo/db/repl/member_state.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/rss/stub_persistence_provider.h"
#include "mongo/db/service_context.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/db/storage/devnull/devnull_kv_engine.h"
#include "mongo/db/storage/exceptions.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/join_thread.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/duration.h"
#include "mongo/util/str.h"

#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

using ::testing::_;

class ReaperTestPersistenceProvider : public rss::StubPersistenceProvider {
public:
    MOCK_METHOD(std::string, name, (), (const, override));
    MOCK_METHOD(bool, usesSchemaEpochs, (), (const, override));
    MOCK_METHOD(uint64_t, getSchemaEpochForTimestamp, (Timestamp ts), (const, override));
};

class ReplicatedIdentDropOpObserverMock : public OpObserverNoop {
public:
    MOCK_METHOD(void,
                onReplicatedIdentDrop,
                (OperationContext * opCtx, const std::string& ident, repl::OpTime& opTime),
                (override));
};

/**
 * Test-only implementation of KVEngine that tracks idents that have been dropped.
 */
class KVEngineMock : public DevNullKVEngine {
public:
    struct DroppedIdent {
        std::string identName;
        // Set for replicated ident drops. boost::none for non-replicated drops.
        boost::optional<uint64_t> schemaEpoch;
    };

    Status dropIdent(RecoveryUnit& ru,
                     std::string_view ident,
                     bool identHasSizeInfo,
                     boost::optional<uint64_t> schemaEpoch,
                     bool waitForLocks) override {
        auto status = dropIdentFn(ru, ident);
        if (status.isOK()) {
            droppedIdents.emplace_back(std::string{ident}, schemaEpoch);
        }
        return status;
    }

    bool hasDataBeenCheckpointed(StorageEngine::CheckpointIteration iteration) const override {
        return iteration < checkpointIteration;
    }

    StorageEngine::CheckpointIteration getCheckpointIteration() const override {
        return checkpointIteration;
    }

    std::unique_lock<std::mutex> lockStepDown() override {
        ++stepdownLockCount;
        return std::unique_lock(_stepdownMutex);
    }

    std::vector<std::string> getDroppedIdentNames() const {
        std::vector<std::string> names;
        for (const auto& droppedIdent : droppedIdents) {
            names.push_back(droppedIdent.identName);
        }
        return names;
    }

    // List of idents removed using dropIdent().
    std::vector<DroppedIdent> droppedIdents;

    // Override to modify dropIdent() behavior.
    using DropIdentFn = std::function<Status(RecoveryUnit&, std::string_view)>;
    DropIdentFn dropIdentFn = [](RecoveryUnit&, std::string_view) {
        return Status::OK();
    };

    StorageEngine::CheckpointIteration checkpointIteration{0};

    // Number of times lockStepDown() was called.
    int stepdownLockCount = 0;

private:
    std::mutex _stepdownMutex;
};

class KVDropPendingIdentReaperTest : public ServiceContextTest {
private:
    void setUp() override;
    void tearDown() override;

public:
    /**
     * Returns mock KVEngine.
     */
    KVEngineMock* getEngine() const;

    /**
     * Returns OperationContext for tests.
     */
    OperationContext* getOpCtx() const;

    void setUsesSchemaEpochs(bool usesSchemaEpochs);

    void expectSchemaEpochForTimestamp(Timestamp ts, uint64_t epoch);

    void setPrimary(bool isPrimary);

    ReplicatedIdentDropOpObserverMock* _opObserverMock = nullptr;

private:
    std::unique_ptr<KVEngineMock> _engineMock;
    ReaperTestPersistenceProvider* _persistenceProviderMock = nullptr;
};

using Timestamps = StorageEngine::TimestampMonitor::Timestamps;
Timestamps makeTimestamps(Timestamp ts) {
    return {ts, ts, ts};
}
Timestamps makeTimestamps(int64_t seconds) {
    return makeTimestamps(Timestamp(Seconds(seconds), 0));
}

Timestamps makeTimestampWithNextInc(const Timestamp& ts) {
    auto inc = Timestamp{ts.getSecs(), ts.getInc() + 1};
    return {inc, inc, inc};
}

void dropIdentAtOldest(KVDropPendingIdentReaper& reaper,
                       Timestamp ts,
                       const std::string& identName) {
    reaper.addDropPendingIdent(StorageEngine::OldestTimestamp{ts},
                               std::make_shared<Ident>(identName));
}

void dropIdentAtStable(KVDropPendingIdentReaper& reaper,
                       Timestamp ts,
                       const std::string& identName) {
    reaper.addDropPendingIdent(StorageEngine::StableTimestamp{ts},
                               std::make_shared<Ident>(identName));
}

void KVDropPendingIdentReaperTest::setUp() {
    ServiceContextTest::setUp();
    repl::ReplicationCoordinator::set(
        getServiceContext(),
        std::make_unique<repl::ReplicationCoordinatorMock>(getServiceContext()));
    auto persistenceProvider = std::make_unique<testing::NiceMock<ReaperTestPersistenceProvider>>();
    _persistenceProviderMock = persistenceProvider.get();
    ON_CALL(*_persistenceProviderMock, name())
        .WillByDefault(testing::Return("ReaperTestPersistenceProvider"));
    rss::ReplicatedStorageService::get(getServiceContext())
        .setPersistenceProvider(std::move(persistenceProvider));

    auto opObserver = std::make_unique<ReplicatedIdentDropOpObserverMock>();
    _opObserverMock = opObserver.get();
    getServiceContext()->setOpObserver(std::move(opObserver));
    setUsesSchemaEpochs(false);
    setPrimary(true);
    rss::consensus::IntentRegistry::get(getServiceContext()).activatePrimaryEnforcement();
    _engineMock = std::make_unique<KVEngineMock>();
}
void KVDropPendingIdentReaperTest::tearDown() {
    _engineMock = {};
    _persistenceProviderMock = nullptr;
    _opObserverMock = nullptr;
    ServiceContextTest::tearDown();
}

KVEngineMock* KVDropPendingIdentReaperTest::getEngine() const {
    ASSERT(_engineMock);
    return _engineMock.get();
}

ServiceContext::UniqueOperationContext makeOpCtx() {
    return cc().makeOperationContext();
}

void KVDropPendingIdentReaperTest::setUsesSchemaEpochs(bool usesSchemaEpochs) {
    ASSERT(_persistenceProviderMock);
    ON_CALL(*_persistenceProviderMock, usesSchemaEpochs())
        .WillByDefault(testing::Return(usesSchemaEpochs));
}

void KVDropPendingIdentReaperTest::expectSchemaEpochForTimestamp(Timestamp ts, uint64_t epoch) {
    ASSERT(_persistenceProviderMock);
    EXPECT_CALL(*_persistenceProviderMock, getSchemaEpochForTimestamp(ts))
        .WillOnce(testing::Return(epoch));
}

void KVDropPendingIdentReaperTest::setPrimary(bool isPrimary) {
    auto replCoord = repl::ReplicationCoordinator::get(getServiceContext());
    ASSERT_OK(replCoord->setFollowerMode(isPrimary ? repl::MemberState::RS_PRIMARY
                                                   : repl::MemberState::RS_SECONDARY));
}

using KVDropPendingIdentReaperTestDeathTest = KVDropPendingIdentReaperTest;
DEATH_TEST_F(KVDropPendingIdentReaperTestDeathTest, DoubleDropIdentFails, "invariant") {
    const std::string identName = "ident";
    KVDropPendingIdentReaper reaper(nullptr);
    dropIdentAtOldest(reaper, Timestamp(1, 0), identName);
    dropIdentAtOldest(reaper, Timestamp(1, 0), identName);
}

DEATH_TEST_F(KVDropPendingIdentReaperTestDeathTest,
             OldestTimestampedDropAfterUnknownDrop,
             "invariant") {
    const std::string identName = "ident";
    KVDropPendingIdentReaper reaper(nullptr);
    reaper.dropUnknownIdent(StorageEngine::OldestTimestamp{Timestamp(1, 0)}, identName);
    dropIdentAtOldest(reaper, Timestamp(1, 0), identName);
}

DEATH_TEST_F(KVDropPendingIdentReaperTestDeathTest,
             StableTimestampedDropAfterUnknownDrop,
             "invariant") {
    const std::string identName = "ident";
    KVDropPendingIdentReaper reaper(nullptr);
    reaper.dropUnknownIdent(StorageEngine::OldestTimestamp{Timestamp(1, 0)}, identName);
    dropIdentAtStable(reaper, Timestamp(1, 0), identName);
}

TEST_F(KVDropPendingIdentReaperTest, DropUnknownIdentOnDropPendingIdent) {
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    dropIdentAtOldest(reaper, Timestamp(10, 0), "oldest-10");
    dropIdentAtStable(reaper, Timestamp(20, 0), "stable-20");
    dropIdentAtOldest(reaper, Timestamp(30, 0), "oldest-30");
    dropIdentAtStable(reaper, Timestamp(40, 0), "stable-40");

    // Simulate RTS and catalog reconciliation at timestamp 20. Drops with timestamps after that
    // are converted to immediate, and drops before are left unchanged.
    reaper.dropUnknownIdent(StorageEngine::OldestTimestamp{Timestamp(25, 0)}, "oldest-10");
    reaper.dropUnknownIdent(StorageEngine::OldestTimestamp{Timestamp(25, 0)}, "stable-20");
    reaper.dropUnknownIdent(StorageEngine::OldestTimestamp{Timestamp(25, 0)}, "oldest-30");
    reaper.dropUnknownIdent(StorageEngine::OldestTimestamp{Timestamp(25, 0)}, "stable-40");

    auto opCtx = makeOpCtx();

    // Drop immediate only
    auto timestamps = makeTimestamps(1);
    reaper.dropIdentsOlderThan(opCtx.get(), timestamps);
    EXPECT_EQ(engine->getDroppedIdentNames(), (std::vector<std::string>{"oldest-30", "stable-40"}));
    engine->droppedIdents.clear();

    // Other two idents should still be properly registered as stable and oldest drops and only be
    // dropped when the correct timestamp is set
    timestamps = makeTimestamps(21);
    timestamps.oldest = Timestamp(1, 0);
    reaper.dropIdentsOlderThan(opCtx.get(), timestamps);
    EXPECT_EQ(engine->getDroppedIdentNames(), std::vector<std::string>{"stable-20"});
    engine->droppedIdents.clear();

    timestamps = makeTimestamps(11);
    timestamps.stable = Timestamp(1, 0);
    reaper.dropIdentsOlderThan(opCtx.get(), timestamps);
    EXPECT_EQ(engine->getDroppedIdentNames(), std::vector<std::string>{"oldest-10"});
}

TEST_F(KVDropPendingIdentReaperTest, DropUnknownIdentWithMultipleDropsAtTheSameTimestamp) {
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    dropIdentAtOldest(reaper, Timestamp(10, 0), "oldest-10-1");
    dropIdentAtOldest(reaper, Timestamp(10, 0), "oldest-10-2");
    dropIdentAtStable(reaper, Timestamp(10, 0), "stable-10");

    // Simulate a catalog reconciliation at timestamp 9 where only oldest-10-2 is missing from the
    // catalog. This doesn't actually happen in practice (it would mean that tables created at
    // different timestamps were dropped at the same timestamp), but the reaper should stay
    // internally consistent.
    reaper.dropUnknownIdent(StorageEngine::OldestTimestamp{Timestamp(9, 0)}, "oldest-10-2");

    auto opCtx = makeOpCtx();

    // Drop immediate only
    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(10));
    EXPECT_EQ(engine->getDroppedIdentNames(), (std::vector<std::string>{"oldest-10-2"}));
    engine->droppedIdents.clear();

    // Drop the other two
    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(11));
    EXPECT_EQ(engine->getDroppedIdentNames(),
              (std::vector<std::string>{"oldest-10-1", "stable-10"}));
}

TEST_F(KVDropPendingIdentReaperTest, DropUnknownIdentImmediate) {
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    reaper.dropUnknownIdent(StorageEngine::Immediate{}, "ident");

    auto opCtx = makeOpCtx();
    reaper.dropIdentsOlderThan(opCtx.get(), Timestamps{});
    EXPECT_EQ(engine->getDroppedIdentNames(), std::vector<std::string>{"ident"});
    EXPECT_EQ(reaper.getNumIdents(), 0UL);
}

DEATH_TEST_F(KVDropPendingIdentReaperTestDeathTest,
             AddDropPendingIdentRejectsNullDropTimestamp,
             "invariant") {
    Timestamp nullDropTimestamp;
    KVDropPendingIdentReaper reaper(getEngine());
    dropIdentAtOldest(reaper, nullDropTimestamp, "ident");
}

TEST_F(KVDropPendingIdentReaperTest,
       AddDropPendingIdentWithDuplicateDropTimestampButDifferentIdent) {
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);

    Timestamp dropTimestamp{Seconds(100), 0};
    std::string identName1 = "ident1";
    std::string identName2 = "ident2";
    std::string identName3 = "ident3";

    dropIdentAtOldest(reaper, dropTimestamp, identName1);
    dropIdentAtOldest(reaper, dropTimestamp, identName2);
    dropIdentAtStable(reaper, dropTimestamp, identName3);

    // getAllIdentNames() returns a set of drop-pending idents known to the reaper.
    auto dropPendingIdents = reaper.getAllIdentNames();
    EXPECT_EQ(dropPendingIdents, (std::set<std::string>{identName1, identName2, identName3}));

    // Check earliest drop timestamp.
    EXPECT_EQ(dropTimestamp, *reaper.getEarliestDropTimestamp());

    // This should have no effect.
    auto opCtx = makeOpCtx();
    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(dropTimestamp));
    EXPECT_EQ(0U, engine->droppedIdents.size());

    // Drop all idents managed by reaper and confirm number of drops.
    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestampWithNextInc(dropTimestamp));
    ASSERT_EQUALS(3U, engine->droppedIdents.size());
    EXPECT_EQ(identName1, engine->droppedIdents[0].identName);
    EXPECT_EQ(identName2, engine->droppedIdents[1].identName);
    EXPECT_EQ(identName3, engine->droppedIdents[2].identName);
}

TEST_F(KVDropPendingIdentReaperTest, DropIdentsOlderThanUsesCorrectTimestamps) {
    auto opCtx = makeOpCtx();

    // Populate the reaper with both oldest and stable timestamped drops, call dropIdentsOlderThan()
    // with the given timestamps, and return the dropped idents.
    auto reapAtTimestamps = [&](int64_t checkpoint, int64_t oldest, int64_t stable) {
        auto engine = getEngine();
        KVDropPendingIdentReaper reaper(engine);
        dropIdentAtOldest(reaper, Timestamp(10, 0), "oldest-10");
        dropIdentAtStable(reaper, Timestamp(10, 0), "stable-10");
        dropIdentAtOldest(reaper, Timestamp(20, 0), "oldest-20");
        dropIdentAtStable(reaper, Timestamp(20, 0), "stable-20");
        dropIdentAtOldest(reaper, Timestamp(30, 0), "oldest-30");
        dropIdentAtStable(reaper, Timestamp(30, 0), "stable-30");
        reaper.dropIdentsOlderThan(
            opCtx.get(), {Timestamp(checkpoint, 0), Timestamp(oldest, 0), Timestamp(stable, 0)});
        auto droppedIdents = engine->getDroppedIdentNames();
        engine->droppedIdents.clear();
        return droppedIdents;
    };

    // All zero reaps nothing since we only have timestamped drops
    EXPECT_EQ(reapAtTimestamps(0, 0, 0).size(), 0U);

    // All tables are expired based on the stable and oldest timestamps, but reaping is limited by
    // checkpoint progress
    EXPECT_EQ(reapAtTimestamps(0, 50, 50),
              (std::vector<std::string>{
                  "oldest-10", "oldest-20", "oldest-30", "stable-10", "stable-20", "stable-30"}));
    EXPECT_EQ(reapAtTimestamps(10, 50, 50), (std::vector<std::string>{}));
    EXPECT_EQ(reapAtTimestamps(10, 50, 50).size(), 0U);
    EXPECT_EQ(reapAtTimestamps(11, 50, 50), (std::vector<std::string>{"oldest-10", "stable-10"}));
    EXPECT_EQ(reapAtTimestamps(21, 50, 50),
              (std::vector<std::string>{"oldest-10", "oldest-20", "stable-10", "stable-20"}));
    EXPECT_EQ(reapAtTimestamps(31, 50, 50),
              (std::vector<std::string>{
                  "oldest-10", "oldest-20", "oldest-30", "stable-10", "stable-20", "stable-30"}));

    // As above, but checking oldest and stable separately to verify the correct timestamp is being
    // used
    EXPECT_EQ(reapAtTimestamps(0, 0, 50),
              (std::vector<std::string>{"stable-10", "stable-20", "stable-30"}));
    EXPECT_EQ(reapAtTimestamps(10, 0, 50), (std::vector<std::string>{}));
    EXPECT_EQ(reapAtTimestamps(10, 0, 50).size(), 0U);
    EXPECT_EQ(reapAtTimestamps(11, 0, 50), (std::vector<std::string>{"stable-10"}));
    EXPECT_EQ(reapAtTimestamps(21, 0, 50), (std::vector<std::string>{"stable-10", "stable-20"}));
    EXPECT_EQ(reapAtTimestamps(31, 0, 50),
              (std::vector<std::string>{"stable-10", "stable-20", "stable-30"}));

    EXPECT_EQ(reapAtTimestamps(0, 50, 0),
              (std::vector<std::string>{"oldest-10", "oldest-20", "oldest-30"}));
    EXPECT_EQ(reapAtTimestamps(10, 50, 0), (std::vector<std::string>{}));
    EXPECT_EQ(reapAtTimestamps(10, 50, 0).size(), 0U);
    EXPECT_EQ(reapAtTimestamps(11, 50, 0), (std::vector<std::string>{"oldest-10"}));
    EXPECT_EQ(reapAtTimestamps(21, 50, 0), (std::vector<std::string>{"oldest-10", "oldest-20"}));
    EXPECT_EQ(reapAtTimestamps(31, 50, 0),
              (std::vector<std::string>{"oldest-10", "oldest-20", "oldest-30"}));

    // Check reaping based on stable timestamp when checkpoint isn't the limiting factor
    EXPECT_EQ(reapAtTimestamps(31, 0, 10), (std::vector<std::string>{}));
    EXPECT_EQ(reapAtTimestamps(31, 0, 11), (std::vector<std::string>{"stable-10"}));
    EXPECT_EQ(reapAtTimestamps(31, 0, 21), (std::vector<std::string>{"stable-10", "stable-20"}));
    EXPECT_EQ(reapAtTimestamps(31, 0, 31),
              (std::vector<std::string>{"stable-10", "stable-20", "stable-30"}));

    // Check reaping based on oldest timestamp when checkpoint isn't the limiting factor
    EXPECT_EQ(reapAtTimestamps(31, 10, 0), (std::vector<std::string>{}));
    EXPECT_EQ(reapAtTimestamps(31, 11, 0), (std::vector<std::string>{"oldest-10"}));
    EXPECT_EQ(reapAtTimestamps(31, 21, 0), (std::vector<std::string>{"oldest-10", "oldest-20"}));
    EXPECT_EQ(reapAtTimestamps(31, 31, 0),
              (std::vector<std::string>{"oldest-10", "oldest-20", "oldest-30"}));

    // Both stable and oldest with different values
    EXPECT_EQ(reapAtTimestamps(31, 10, 10), (std::vector<std::string>{}));
    EXPECT_EQ(reapAtTimestamps(31, 21, 11),
              (std::vector<std::string>{"oldest-10", "oldest-20", "stable-10"}));
    EXPECT_EQ(reapAtTimestamps(31, 11, 21),
              (std::vector<std::string>{"oldest-10", "stable-10", "stable-20"}));
}

TEST_F(KVDropPendingIdentReaperTest, DropIdentsOlderThanSkipsIdentsStillReferencedElsewhere) {
    auto opCtx = makeOpCtx();
    auto engine = getEngine();
    const Timestamp dropTimestamp{Seconds(100), 0};
    const auto laterThanDropTimestamp = makeTimestamps(200);
    std::string identNames[4] = {"ident1", "ident2", "ident3", "ident4"};

    KVDropPendingIdentReaper reaper(engine);

    {
        // Keep references to 2 idents; and then make 2 more idents and release their references
        // after giving them to the reaper. The latter 2 should be droppable; the former 2
        // should not be droppable.
        std::shared_ptr<Ident> ident0 = std::make_shared<Ident>(identNames[0]);
        std::shared_ptr<Ident> ident1 = std::make_shared<Ident>(identNames[1]);
        {
            std::shared_ptr<Ident> ident2 = std::make_shared<Ident>(identNames[2]);
            std::shared_ptr<Ident> ident3 = std::make_shared<Ident>(identNames[3]);
            reaper.addDropPendingIdent(StorageEngine::OldestTimestamp{dropTimestamp}, ident0);
            reaper.addDropPendingIdent(StorageEngine::OldestTimestamp{dropTimestamp}, ident1);
            reaper.addDropPendingIdent(StorageEngine::OldestTimestamp{dropTimestamp}, ident2);
            reaper.addDropPendingIdent(StorageEngine::OldestTimestamp{dropTimestamp}, ident3);
        }

        // All the idents have dropTimestamps old enough to drop, but only ident2 and ident3
        // should be dropped because ident0 and ident1 are still referenced.
        reaper.dropIdentsOlderThan(opCtx.get(), laterThanDropTimestamp);
        ASSERT_EQUALS(2U, engine->droppedIdents.size());
        EXPECT_EQ(identNames[2], engine->droppedIdents[0].identName);
        EXPECT_EQ(identNames[3], engine->droppedIdents[1].identName);
        EXPECT_EQ(dropTimestamp, reaper.getEarliestDropTimestamp());
    }

    // Now the ident0 and ident1 references have been released and only the reaper retains
    // references to them and should be able to drop them..
    reaper.dropIdentsOlderThan(opCtx.get(), laterThanDropTimestamp);
    ASSERT_EQUALS(4U, engine->droppedIdents.size());
    EXPECT_EQ(identNames[0], engine->droppedIdents[2].identName);
    EXPECT_EQ(identNames[1], engine->droppedIdents[3].identName);
    EXPECT_FALSE(reaper.getEarliestDropTimestamp());
}

TEST_F(KVDropPendingIdentReaperTest, MarkUnknownIdentInUse) {
    const std::string identName = "ident";
    KVDropPendingIdentReaper reaper(getEngine());
    EXPECT_FALSE(reaper.markIdentInUse(identName));
}

TEST_F(KVDropPendingIdentReaperTest, MarkUnexpiredIdentInUse) {
    const std::string identName = "ident";
    const Timestamp dropTimestamp = Timestamp(50, 50);
    auto engine = getEngine();

    KVDropPendingIdentReaper reaper(engine);

    // The reaper will not have an expired reference to the ident.
    std::shared_ptr<Ident> ident = std::make_shared<Ident>(identName);
    reaper.addDropPendingIdent(StorageEngine::OldestTimestamp{dropTimestamp}, ident);

    EXPECT_EQ(dropTimestamp, *reaper.getEarliestDropTimestamp());

    // Marking an unexpired ident as in-use will return a shared_ptr to that ident.
    std::shared_ptr<Ident> newIdent = reaper.markIdentInUse(identName);
    EXPECT_EQ(ident, newIdent);
    EXPECT_EQ(2, ident.use_count());

    auto opCtx = makeOpCtx();
    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(Timestamp::max()));
    EXPECT_EQ(0U, engine->droppedIdents.size());

    // Remove the references to the ident so that the reaper can drop it the next time.
    ident.reset();
    newIdent.reset();

    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(Timestamp::max()));
    ASSERT_EQUALS(1U, engine->droppedIdents.size());
    EXPECT_EQ(identName, engine->droppedIdents.front().identName);
}

TEST_F(KVDropPendingIdentReaperTest, MarkExpiredIdentInUse) {
    const std::string identName = "ident";
    const Timestamp dropTimestamp = Timestamp(50, 50);
    auto engine = getEngine();

    KVDropPendingIdentReaper reaper(engine);
    {
        // The reaper will have an expired weak_ptr to the ident.
        std::shared_ptr<Ident> ident = std::make_shared<Ident>(identName);
        reaper.addDropPendingIdent(StorageEngine::OldestTimestamp{dropTimestamp}, ident);
    }

    EXPECT_EQ(dropTimestamp, *reaper.getEarliestDropTimestamp());

    // Mark the ident as in use to prevent the reaper from dropping it.
    std::shared_ptr<Ident> ident = reaper.markIdentInUse(identName);
    EXPECT_EQ(1, ident.use_count());

    // The reaper should continue to return pointers to the same ident after creating a new one
    EXPECT_EQ(ident, reaper.markIdentInUse(identName));

    auto opCtx = makeOpCtx();
    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(Timestamp::max()));
    EXPECT_EQ(0U, engine->droppedIdents.size());

    // Remove the reference to the ident so that the reaper can drop it the next time.
    ident.reset();

    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(Timestamp::max()));
    ASSERT_EQUALS(1U, engine->droppedIdents.size());
    EXPECT_EQ(identName, engine->droppedIdents.front().identName);
}

DEATH_TEST_F(KVDropPendingIdentReaperTestDeathTest,
             DropIdentsOlderThanTerminatesIfKVEngineFailsToDropIdent,
             "Failed to remove drop-pending ident") {
    Timestamp dropTimestamp{Seconds{1}, 0};
    std::string identName = "myident";

    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    {
        // The reaper must have the only reference to the ident before it will drop it.
        std::shared_ptr<Ident> ident = std::make_shared<Ident>(identName);
        reaper.addDropPendingIdent(StorageEngine::OldestTimestamp{dropTimestamp}, ident);
    }
    EXPECT_EQ(dropTimestamp, *reaper.getEarliestDropTimestamp());

    // Make KVEngineMock::dropIndent() fail.
    engine->dropIdentFn = [&identName](RecoveryUnit& ru, std::string_view identToDropName) {
        ASSERT_EQUALS(identName, identToDropName);
        return Status(ErrorCodes::OperationFailed, "Mock KV engine dropIndent() failed.");
    };

    auto opCtx = makeOpCtx();
    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestampWithNextInc(dropTimestamp));
}

TEST_F(KVDropPendingIdentReaperTest, DropIdentsOlderThanRetriesOnWriteConflict) {
    Timestamp dropTimestamp{Seconds{1}, 0};
    std::string identName = "myident";

    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    {
        std::shared_ptr<Ident> ident = std::make_shared<Ident>(identName);
        reaper.addDropPendingIdent(StorageEngine::OldestTimestamp{dropTimestamp}, ident);
    }

    int attempts = 0;
    engine->dropIdentFn = [&](RecoveryUnit&, std::string_view) -> Status {
        if (++attempts < 2) {
            return Status(ErrorCodes::WriteConflict, "simulated write conflict at commit");
        }
        return Status::OK();
    };

    auto opCtx = makeOpCtx();
    // First call: WriteConflict should not crash, ident remains pending.
    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestampWithNextInc(dropTimestamp));
    EXPECT_TRUE(engine->droppedIdents.empty());
    EXPECT_EQ(1, attempts);

    // Second call: succeeds.
    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestampWithNextInc(dropTimestamp));
    EXPECT_EQ(1U, engine->droppedIdents.size());
    EXPECT_EQ(identName, engine->droppedIdents[0].identName);
}

TEST_F(KVDropPendingIdentReaperTest, DropIdentsOlderThanRetriesOnObjectIsBusy) {
    Timestamp dropTimestamp{Seconds{1}, 0};
    std::string identName = "myident";

    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    {
        std::shared_ptr<Ident> ident = std::make_shared<Ident>(identName);
        reaper.addDropPendingIdent(StorageEngine::OldestTimestamp{dropTimestamp}, ident);
    }

    engine->dropIdentFn = [](RecoveryUnit&, std::string_view) -> Status {
        return Status(ErrorCodes::ObjectIsBusy, "simulated EBUSY from WiredTiger");
    };

    auto opCtx = makeOpCtx();
    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestampWithNextInc(dropTimestamp));
    EXPECT_TRUE(engine->droppedIdents.empty());
    EXPECT_EQ(reaper.getAllIdentNames(), (std::set<std::string>{identName}));

    // Second call without the injected error completes the drop.
    engine->dropIdentFn = [](RecoveryUnit&, std::string_view) {
        return Status::OK();
    };
    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestampWithNextInc(dropTimestamp));
    EXPECT_EQ(engine->getDroppedIdentNames(), (std::vector<std::string>{identName}));
    EXPECT_TRUE(reaper.getAllIdentNames().empty());
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropUnknownIdent) {
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    auto opCtx = makeOpCtx();
    ASSERT_OK(reaper.immediatelyCompletePendingDrop(opCtx.get(), "nonexistent ident"));
    EXPECT_EQ(0U, engine->droppedIdents.size());
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropUntimestampedDrop) {
    const std::string identName = "ident";
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    reaper.addDropPendingIdent(StorageEngine::Immediate{}, std::make_shared<Ident>(identName));

    auto opCtx = makeOpCtx();
    ASSERT_OK(reaper.immediatelyCompletePendingDrop(opCtx.get(), identName));
    EXPECT_EQ(engine->getDroppedIdentNames(), std::vector{identName});
    EXPECT_TRUE(reaper.getAllIdentNames().empty());
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropOldestTimestampedDrop) {
    const std::string identName = "ident";
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    dropIdentAtOldest(reaper, Timestamp(50, 50), identName);

    EXPECT_EQ(reaper.immediatelyCompletePendingDrop(makeOpCtx().get(), identName),
              ErrorCodes::ObjectIsBusy);
    EXPECT_TRUE(engine->droppedIdents.empty());
    EXPECT_EQ(reaper.getAllIdentNames(), std::set{identName});
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropStableTimestampedDrop) {
    const std::string identName = "ident";
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    dropIdentAtStable(reaper, Timestamp(50, 50), identName);

    EXPECT_EQ(reaper.immediatelyCompletePendingDrop(makeOpCtx().get(), identName),
              ErrorCodes::ObjectIsBusy);
    EXPECT_TRUE(engine->droppedIdents.empty());
    EXPECT_EQ(reaper.getAllIdentNames(), std::set{identName});
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropTimestampedDropAtTimestampPassesTimestamp) {
    const std::string identName = "ident";
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    Timestamp pendingDropTimestamp(50, 0);
    Timestamp replicatedIdentDropTimestamp(60, 0);
    dropIdentAtOldest(reaper, pendingDropTimestamp, identName);

    const uint64_t expectedSchemaEpoch = 42;
    expectSchemaEpochForTimestamp(replicatedIdentDropTimestamp, expectedSchemaEpoch);

    auto opCtx = makeOpCtx();
    ASSERT_OK(reaper.immediatelyCompletePendingDropAtTimestamp(
        opCtx.get(), identName, replicatedIdentDropTimestamp));

    // Assert ident was dropped with the expected schema epoch.
    EXPECT_EQ(engine->getDroppedIdentNames(), std::vector{identName});
    ASSERT_EQUALS(engine->droppedIdents.size(), 1U);
    EXPECT_EQ(engine->droppedIdents.front().identName, identName);
    EXPECT_EQ(engine->droppedIdents.front().schemaEpoch, expectedSchemaEpoch);

    // Assert the ident is no longer tracked as pending by the reaper.
    EXPECT_TRUE(reaper.getAllIdentNames().empty());
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropAtTimestampUnknownIdentReturnsOK) {
    const std::string identName = "nonexistent ident";
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);

    auto opCtx = makeOpCtx();
    ASSERT_OK(
        reaper.immediatelyCompletePendingDropAtTimestamp(opCtx.get(), identName, Timestamp(1, 0)));
    EXPECT_TRUE(engine->droppedIdents.empty());
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropAtTimestampReportsDropErrors) {
    const std::string identName = "ident";
    Timestamp dropTimestamp(50, 0);
    Timestamp replicatedIdentDropTimestamp(60, 0);
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    dropIdentAtOldest(reaper, dropTimestamp, identName);

    auto opCtx = makeOpCtx();
    engine->dropIdentFn = [](RecoveryUnit&, std::string_view) {
        return Status(ErrorCodes::OperationFailed, "Mock KV engine dropIndent() failed.");
    };
    EXPECT_EQ(reaper.immediatelyCompletePendingDropAtTimestamp(
                  opCtx.get(), identName, replicatedIdentDropTimestamp),
              ErrorCodes::OperationFailed);
    EXPECT_TRUE(engine->droppedIdents.empty());
    EXPECT_EQ(reaper.getAllIdentNames(), std::set{identName});
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropAtTimestampRetriesOnObjectIsBusy) {
    const std::string identName = "ident";
    Timestamp dropTimestamp(50, 0);
    Timestamp replicatedIdentDropTimestamp(60, 0);
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    dropIdentAtOldest(reaper, dropTimestamp, identName);

    int attempts = 0;
    engine->dropIdentFn = [&](RecoveryUnit&, std::string_view) -> Status {
        if (++attempts < 3) {
            return Status(ErrorCodes::ObjectIsBusy, "Mock EBUSY");
        }
        return Status::OK();
    };

    auto opCtx = makeOpCtx();
    ASSERT_OK(reaper.immediatelyCompletePendingDropAtTimestamp(
        opCtx.get(), identName, replicatedIdentDropTimestamp));
    EXPECT_EQ(attempts, 3);
    EXPECT_EQ(engine->getDroppedIdentNames(), std::vector{identName});
    EXPECT_TRUE(reaper.getAllIdentNames().empty());
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropAtTimestampReturnsInterruptStatus) {
    const std::string identName = "ident";
    Timestamp dropTimestamp(50, 0);
    Timestamp replicatedIdentDropTimestamp(60, 0);
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    dropIdentAtOldest(reaper, dropTimestamp, identName);

    auto opCtx = makeOpCtx();
    engine->dropIdentFn = [&](RecoveryUnit&, std::string_view) -> Status {
        opCtx->markKilled(ErrorCodes::InterruptedAtShutdown);
        return Status(ErrorCodes::ObjectIsBusy, "Mock EBUSY");
    };

    EXPECT_EQ(reaper.immediatelyCompletePendingDropAtTimestamp(
                  opCtx.get(), identName, replicatedIdentDropTimestamp),
              ErrorCodes::InterruptedAtShutdown);
    EXPECT_TRUE(engine->droppedIdents.empty());
    EXPECT_EQ(reaper.getAllIdentNames(), std::set{identName});
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropAtTimestampTreatsLiveDropTokenAsBusy) {
    const std::string identName = "ident";
    const Timestamp dropTimestamp(50, 0);
    const Timestamp replicatedIdentDropTimestamp(60, 0);

    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);

    // Hold the drop token to simulate a reader that still references the ident.
    auto ident = std::make_shared<Ident>(identName);
    reaper.addDropPendingIdent(StorageEngine::OldestTimestamp{dropTimestamp}, ident);

    // Kill the operation so that the retry loop terminates. We only check for interrupts after
    // attempting a drop, so this should fail to drop once and then interrupt before retrying.
    auto opCtx = makeOpCtx();
    opCtx->markKilled(ErrorCodes::InterruptedAtShutdown);

    EXPECT_EQ(reaper.immediatelyCompletePendingDropAtTimestamp(
                  opCtx.get(), identName, replicatedIdentDropTimestamp),
              ErrorCodes::InterruptedAtShutdown);
    EXPECT_TRUE(engine->droppedIdents.empty());
    EXPECT_EQ(reaper.getAllIdentNames(), std::set{identName});
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropAtTimestampCompletesAfterDropTokenReleased) {
    const std::string identName = "ident";
    const Timestamp dropTimestamp(50, 0);
    const Timestamp replicatedIdentDropTimestamp(60, 0);
    const uint64_t expectedSchemaEpoch = 42;

    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);

    auto ident = std::make_shared<Ident>(identName);
    reaper.addDropPendingIdent(StorageEngine::OldestTimestamp{dropTimestamp}, ident);

    expectSchemaEpochForTimestamp(replicatedIdentDropTimestamp, expectedSchemaEpoch);
    auto opCtx = makeOpCtx();

    // Release the last reference from another thread while the drop is being applied. Since this
    // relies on sleep it may spuriously pass, but should never spuriously fail.
    unittest::JoinThread releaser([ident = std::move(ident)]() mutable {
        sleepmillis(50);
        ident.reset();
    });
    ASSERT_OK(reaper.immediatelyCompletePendingDropAtTimestamp(
        opCtx.get(), identName, replicatedIdentDropTimestamp));

    EXPECT_EQ(engine->getDroppedIdentNames(), std::vector{identName});
    ASSERT_EQUALS(engine->droppedIdents.size(), 1U);
    EXPECT_EQ(engine->droppedIdents.front().schemaEpoch, expectedSchemaEpoch);
    EXPECT_TRUE(reaper.getAllIdentNames().empty());
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropAtTimestampTooEarlyReturnsObjectIsBusy) {
    const std::string identName = "ident";
    Timestamp dropTimestamp(50, 50);

    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    dropIdentAtOldest(reaper, dropTimestamp, identName);

    // When identDropTs < collDropTs => Error.
    auto opCtx = makeOpCtx();
    EXPECT_EQ(
        reaper.immediatelyCompletePendingDropAtTimestamp(opCtx.get(), identName, Timestamp(50, 49)),
        ErrorCodes::ObjectIsBusy);
    EXPECT_TRUE(engine->droppedIdents.empty());
    EXPECT_EQ(reaper.getAllIdentNames(), std::set{identName});

    // When identDropTs == collDropTs => Error.
    EXPECT_EQ(
        reaper.immediatelyCompletePendingDropAtTimestamp(opCtx.get(), identName, dropTimestamp),
        ErrorCodes::ObjectIsBusy);
    EXPECT_TRUE(engine->droppedIdents.empty());
    EXPECT_EQ(reaper.getAllIdentNames(), std::set{identName});
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropAtTimestampOnlyCompletesTimestampedDrops) {
    const std::string identName = "ident";
    Timestamp dropTimestamp(50, 50);

    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    reaper.addDropPendingIdent(StorageEngine::Immediate{}, std::make_shared<Ident>("immediate"));
    reaper.addDropPendingIdent(StorageEngine::CheckpointIteration{0},
                               std::make_shared<Ident>("checkpoint"));

    // When identDropTs < collDropTs => Error.
    auto opCtx = makeOpCtx();
    EXPECT_EQ(reaper.immediatelyCompletePendingDropAtTimestamp(
                  opCtx.get(), "immediate", Timestamp(50, 49)),
              ErrorCodes::BadValue);
    EXPECT_EQ(reaper.immediatelyCompletePendingDropAtTimestamp(
                  opCtx.get(), "checkpoint", Timestamp(50, 49)),
              ErrorCodes::BadValue);
    EXPECT_TRUE(engine->droppedIdents.empty());
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropImpreciseTimestamp) {
    const std::string identName = "ident";
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    reaper.dropUnknownIdent(StorageEngine::OldestTimestamp{Timestamp(50, 50)}, identName);

    auto opCtx = makeOpCtx();
    ASSERT_OK(reaper.immediatelyCompletePendingDrop(opCtx.get(), identName));
    EXPECT_EQ(engine->getDroppedIdentNames(), std::vector{identName});
    EXPECT_TRUE(reaper.getAllIdentNames().empty());
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropIdentNotInCatalog) {
    const std::string identName = "ident";
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    reaper.dropUnknownIdent(StorageEngine::OldestTimestamp{Timestamp(50, 50)}, identName);

    auto opCtx = makeOpCtx();
    ASSERT_OK(reaper.immediatelyCompletePendingDrop(opCtx.get(), identName));
    EXPECT_EQ(engine->getDroppedIdentNames(), std::vector{identName});
    EXPECT_TRUE(reaper.getAllIdentNames().empty());
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropOnlyDropsTheRequestedIdent) {
    const std::string identName = "ident";
    const std::string otherIdentName = "ident2";
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    reaper.addDropPendingIdent(StorageEngine::Immediate{}, std::make_shared<Ident>(identName));
    reaper.addDropPendingIdent(StorageEngine::Immediate{}, std::make_shared<Ident>(otherIdentName));

    auto opCtx = makeOpCtx();
    ASSERT_OK(reaper.immediatelyCompletePendingDrop(opCtx.get(), identName));
    EXPECT_EQ(engine->getDroppedIdentNames(), std::vector{identName});
    EXPECT_EQ(reaper.getAllIdentNames(), std::set{otherIdentName});
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyDropReportsDropErrors) {
    const std::string identName = "ident";
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    reaper.addDropPendingIdent(StorageEngine::Immediate{}, std::make_shared<Ident>(identName));

    auto opCtx = makeOpCtx();
    engine->dropIdentFn = [](RecoveryUnit&, std::string_view) {
        return Status(ErrorCodes::OperationFailed, "Mock KV engine dropIndent() failed.");
    };
    EXPECT_EQ(reaper.immediatelyCompletePendingDrop(opCtx.get(), identName),
              ErrorCodes::OperationFailed);
    EXPECT_TRUE(engine->droppedIdents.empty());

    // If we had untracked the ident on error this would return Status::OK()
    EXPECT_EQ(reaper.immediatelyCompletePendingDrop(opCtx.get(), identName),
              ErrorCodes::OperationFailed);
}

DEATH_TEST_F(KVDropPendingIdentReaperTestDeathTest, ImmediatelyDropIdentInUse, "invariant") {
    auto ident = std::make_shared<Ident>("ident");
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    reaper.addDropPendingIdent(StorageEngine::Immediate{}, ident);

    auto opCtx = makeOpCtx();
    reaper.immediatelyCompletePendingDrop(opCtx.get(), ident->getIdent()).ignore();
}

TEST_F(KVDropPendingIdentReaperTest, RollbackDropsAfterStableTimestamp) {
    KVDropPendingIdentReaper reaper(nullptr);
    reaper.addDropPendingIdent(StorageEngine::CheckpointIteration(1),
                               std::make_shared<Ident>("checkpoint"));
    reaper.addDropPendingIdent(StorageEngine::Immediate{},
                               std::make_shared<Ident>("StorageEngine::Immediate{}"));
    reaper.addDropPendingIdent(StorageEngine::OldestTimestamp{Timestamp(1, 0)},
                               std::make_shared<Ident>("OldestTimestamp(1, 0)"));
    reaper.addDropPendingIdent(StorageEngine::OldestTimestamp{Timestamp(2, 0)},
                               std::make_shared<Ident>("OldestTimestamp(2, 0)"));
    reaper.addDropPendingIdent(StorageEngine::StableTimestamp{Timestamp(1, 0)},
                               std::make_shared<Ident>("StableTimestamp(1, 0)"));
    reaper.addDropPendingIdent(StorageEngine::StableTimestamp{Timestamp(2, 0)},
                               std::make_shared<Ident>("StableTimestamp(2, 0)"));

    auto opCtx = makeOpCtx();
    reaper.rollbackDropsAfterStableTimestamp(Timestamp(3, 0));
    EXPECT_EQ(reaper.getNumIdents(), 6);  // did not remove any
    reaper.rollbackDropsAfterStableTimestamp(Timestamp(1, 0));
    EXPECT_EQ(reaper.getAllIdentNames(),
              (std::set<std::string>{
                  "StorageEngine::Immediate{}",
                  "checkpoint",
                  "OldestTimestamp(1, 0)",
                  "StableTimestamp(1, 0)",
              }));
    reaper.rollbackDropsAfterStableTimestamp(Timestamp::min());
    EXPECT_EQ(reaper.getAllIdentNames(),
              (std::set<std::string>{"StorageEngine::Immediate{}", "checkpoint"}));
}

TEST_F(KVDropPendingIdentReaperTest, DropIdentsChecksForInterruptsBeforeDropping) {
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);

    Timestamp dropTimestamp{Seconds(10), 0};
    std::string identName = "ident";

    dropIdentAtOldest(reaper, dropTimestamp, identName);
    {
        auto opCtx = makeOpCtx();
        opCtx->markKilled();
        ASSERT_THROWS_CODE(
            reaper.dropIdentsOlderThan(opCtx.get(), makeTimestampWithNextInc(dropTimestamp)),
            DBException,
            ErrorCodes::Interrupted);
        EXPECT_EQ(0U, engine->droppedIdents.size());
    }

    {
        auto opCtx = makeOpCtx();
        reaper.dropIdentsOlderThan(opCtx.get(), makeTimestampWithNextInc(dropTimestamp));
        EXPECT_EQ(1U, engine->droppedIdents.size());
    }
}

TEST_F(KVDropPendingIdentReaperTest, DropIdentsOlderThan_ASCPrimaryAndSecondaryDropIndependently) {
    setUsesSchemaEpochs(false);
    auto engine = getEngine();

    // Expect the replicated ident drop observer NOT to be called.
    EXPECT_CALL(*_opObserverMock, onReplicatedIdentDrop(_, _, _)).Times(0);

    auto opCtx = makeOpCtx();
    auto runDropCase = [&](bool isPrimary, const std::string& identName) {
        setPrimary(isPrimary);
        KVDropPendingIdentReaper reaper(engine);
        dropIdentAtOldest(reaper, Timestamp(10, 0), identName);
        reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(11));
    };

    runDropCase(true, "ident-1");
    runDropCase(false, "ident-2");

    EXPECT_EQ((std::vector<std::string>{"ident-1", "ident-2"}), engine->getDroppedIdentNames());
    ASSERT_EQUALS(2U, engine->droppedIdents.size());
    EXPECT_EQ(0, engine->stepdownLockCount);
    EXPECT_FALSE(engine->droppedIdents[0].schemaEpoch);
    EXPECT_FALSE(engine->droppedIdents[1].schemaEpoch);
}

TEST_F(KVDropPendingIdentReaperTest, DropIdentsOlderThan_DSCPrimaryReplicatesIdentDrop) {
    setUsesSchemaEpochs(true);
    setPrimary(true);

    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    const std::string identName("my-ident");
    const Timestamp replicatedIdentDropOpTime(100, 0);
    const uint64_t expectedSchemaEpoch = 42;
    dropIdentAtOldest(reaper, Timestamp(10, 0), identName);

    EXPECT_CALL(*_opObserverMock, onReplicatedIdentDrop(_, identName, _))
        .WillOnce([&](OperationContext*, const std::string&, repl::OpTime& opTime) {
            opTime = repl::OpTime(replicatedIdentDropOpTime, repl::OpTime::kUninitializedTerm);
        });
    expectSchemaEpochForTimestamp(replicatedIdentDropOpTime, expectedSchemaEpoch);

    auto opCtx = makeOpCtx();
    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(11));

    ASSERT_EQUALS(1U, engine->droppedIdents.size());
    EXPECT_EQ(identName, engine->droppedIdents.front().identName);
    EXPECT_EQ(expectedSchemaEpoch, engine->droppedIdents.front().schemaEpoch.value());
    EXPECT_EQ(1, engine->stepdownLockCount);
}

// Replicating a primary ident drop writes an oplog entry, which can throw a transient
// WriteConflict. That must not escape as a non-OK status that dropIdentsOlderThan() treats as fatal
// (fassert 51022). Instead the ident stays drop-pending and the whole drop is redone on a later
// pass.
TEST_F(KVDropPendingIdentReaperTest,
       DropIdentsOlderThan_DSCPrimaryLeavesIdentDropPendingOnWriteConflict) {
    setUsesSchemaEpochs(true);
    setPrimary(true);

    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);
    const std::string identName("my-ident");
    const Timestamp replicatedIdentDropOpTime(100, 0);
    const uint64_t expectedSchemaEpoch = 42;
    dropIdentAtOldest(reaper, Timestamp(10, 0), identName);

    // The first pass throws a WriteConflict while replicating the drop; the second succeeds.
    EXPECT_CALL(*_opObserverMock, onReplicatedIdentDrop(_, identName, _))
        .WillOnce([](OperationContext*, const std::string&, repl::OpTime&) {
            throwWriteConflictException("simulated WriteConflict while replicating ident drop");
        })
        .WillOnce([&](OperationContext*, const std::string&, repl::OpTime& opTime) {
            opTime = repl::OpTime(replicatedIdentDropOpTime, repl::OpTime::kUninitializedTerm);
        });
    // The conflict happens before the drop is attempted, so the epoch is only computed on the
    // second pass.
    expectSchemaEpochForTimestamp(replicatedIdentDropOpTime, expectedSchemaEpoch);

    auto opCtx = makeOpCtx();

    // Must not fassert. Nothing was dropped and the ident is still pending.
    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(11));
    EXPECT_TRUE(engine->droppedIdents.empty());
    EXPECT_EQ(1U, reaper.getNumIdents());
    EXPECT_EQ((std::set<std::string>{identName}), reaper.getAllIdentNames());

    reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(11));

    ASSERT_EQUALS(1U, engine->droppedIdents.size());
    EXPECT_EQ(identName, engine->droppedIdents.front().identName);
    EXPECT_EQ(expectedSchemaEpoch, engine->droppedIdents.front().schemaEpoch.value());
    EXPECT_EQ(0U, reaper.getNumIdents());
}

TEST_F(KVDropPendingIdentReaperTest, DropIdentsOlderThan_DSCPrimaryOnlyReplicatesTimestampedDrops) {
    setUsesSchemaEpochs(true);
    setPrimary(true);

    auto engine = getEngine();
    auto opCtx = makeOpCtx();
    {
        const std::string identName("i-timestamped-drop");
        const Timestamp replicatedIdentDropOpTime(200, 0);
        KVDropPendingIdentReaper reaper(engine);
        EXPECT_CALL(*_opObserverMock, onReplicatedIdentDrop(_, identName, _))
            .WillOnce([&](OperationContext*, const std::string&, repl::OpTime& opTime) {
                opTime = repl::OpTime(replicatedIdentDropOpTime, repl::OpTime::kUninitializedTerm);
            });
        dropIdentAtOldest(reaper, Timestamp(10, 0), identName);
        reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(11));
        EXPECT_EQ(1U, engine->droppedIdents.size());
        engine->droppedIdents.clear();
    }

    {
        KVDropPendingIdentReaper reaper(engine);
        const std::string identName("i-drop-on-CheckpointIteration");
        engine->checkpointIteration = StorageEngine::CheckpointIteration{5};
        reaper.addDropPendingIdent(engine->checkpointIteration, std::make_shared<Ident>(identName));
        EXPECT_CALL(*_opObserverMock, onReplicatedIdentDrop(_, _, _)).Times(0);
        reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(1000000));
        EXPECT_TRUE(engine->droppedIdents.empty());
        engine->checkpointIteration = StorageEngine::CheckpointIteration{6};
        reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(1000000));
        ASSERT_EQUALS((std::vector<std::string>{identName}), engine->getDroppedIdentNames());
        EXPECT_FALSE(engine->droppedIdents.front().schemaEpoch);
        engine->droppedIdents.clear();
    }

    {
        KVDropPendingIdentReaper reaper(engine);
        const std::string identName("i-drop-immediately");
        reaper.addDropPendingIdent(StorageEngine::Immediate{}, std::make_shared<Ident>(identName));
        EXPECT_CALL(*_opObserverMock, onReplicatedIdentDrop(_, _, _)).Times(0);
        reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(11));
        ASSERT_EQUALS((std::vector<std::string>{identName}), engine->getDroppedIdentNames());
        EXPECT_FALSE(engine->droppedIdents.front().schemaEpoch);
    }
}

TEST_F(KVDropPendingIdentReaperTest,
       DropIdentsOlderThan_DSCSecondaryTimestampedDropReapedAfterBecomingPrimary) {
    setUsesSchemaEpochs(true);
    setPrimary(false);

    auto engine = getEngine();
    auto opCtx = makeOpCtx();

    {
        const std::string identName("dscSecondary");
        KVDropPendingIdentReaper reaper(engine);
        dropIdentAtOldest(reaper, Timestamp(10, 0), identName);
        EXPECT_CALL(*_opObserverMock, onReplicatedIdentDrop(_, _, _)).Times(0);
        reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(11));

        EXPECT_TRUE(engine->droppedIdents.empty());
        EXPECT_EQ((std::set<std::string>{identName}), reaper.getAllIdentNames());
        testing::Mock::VerifyAndClearExpectations(_opObserverMock);

        // Once the same node becomes primary, the pending ident should be reaped.
        setPrimary(true);
        const Timestamp primaryDropOpTime(300, 0);
        const uint64_t expectedSchemaEpoch = 42;
        EXPECT_CALL(*_opObserverMock, onReplicatedIdentDrop(_, identName, _))
            .WillOnce([&](OperationContext*, const std::string&, repl::OpTime& opTime) {
                opTime = repl::OpTime(primaryDropOpTime, repl::OpTime::kUninitializedTerm);
            });
        expectSchemaEpochForTimestamp(primaryDropOpTime, expectedSchemaEpoch);
        reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(11));
        ASSERT_EQUALS((std::vector{identName}), engine->getDroppedIdentNames());
        ASSERT(engine->droppedIdents.front().schemaEpoch);
        EXPECT_EQ(expectedSchemaEpoch, engine->droppedIdents.front().schemaEpoch.value());
        engine->droppedIdents.clear();
    }
}

TEST_F(KVDropPendingIdentReaperTest, DropIdentsOlderThan_DSCSecondaryDoesOnlyUnreplicatedDrops) {
    setUsesSchemaEpochs(true);
    setPrimary(false);

    auto engine = getEngine();
    auto opCtx = makeOpCtx();
    EXPECT_CALL(*_opObserverMock, onReplicatedIdentDrop(_, _, _)).Times(0);

    {
        KVDropPendingIdentReaper reaper(engine);
        const std::string identName("timestampedSecondary");
        dropIdentAtOldest(reaper, Timestamp(10, 0), identName);
        reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(11));
        EXPECT_TRUE(engine->droppedIdents.empty());
        EXPECT_EQ((std::set<std::string>{identName}), reaper.getAllIdentNames());
    }

    {
        KVDropPendingIdentReaper reaper(engine);
        const std::string identName("secondaryCheckpointStyle");
        engine->checkpointIteration = StorageEngine::CheckpointIteration{5};
        reaper.addDropPendingIdent(engine->checkpointIteration, std::make_shared<Ident>(identName));
        reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(1000000));
        EXPECT_TRUE(engine->droppedIdents.empty());
        engine->checkpointIteration = StorageEngine::CheckpointIteration{6};
        reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(1000000));
        ASSERT_EQUALS((std::vector<std::string>{identName}), engine->getDroppedIdentNames());
        EXPECT_FALSE(engine->droppedIdents.front().schemaEpoch);
        engine->droppedIdents.clear();
    }

    {
        KVDropPendingIdentReaper reaper(engine);
        const std::string identName("secondaryImmediate");
        reaper.addDropPendingIdent(StorageEngine::Immediate{}, std::make_shared<Ident>(identName));
        reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(11));
        ASSERT_EQUALS((std::vector<std::string>{identName}), engine->getDroppedIdentNames());
        EXPECT_FALSE(engine->droppedIdents.front().schemaEpoch);
    }
}

TEST_F(KVDropPendingIdentReaperTest, ImmediatelyCompletePendingDropWorksAfterInterruptedDrop) {
    auto engine = getEngine();
    KVDropPendingIdentReaper reaper(engine);

    std::string identName = "ident";

    reaper.addDropPendingIdent(StorageEngine::Immediate{}, std::make_shared<Ident>(identName));

    {
        auto opCtx = makeOpCtx();
        opCtx->markKilled();
        ASSERT_THROWS_CODE(
            reaper.dropIdentsOlderThan(opCtx.get(), makeTimestamps(Timestamp::min())),
            DBException,
            ErrorCodes::Interrupted);
        EXPECT_EQ(0U, engine->droppedIdents.size());
    }

    {
        auto opCtx = makeOpCtx();
        ASSERT_OK(reaper.immediatelyCompletePendingDrop(opCtx.get(), identName));
        EXPECT_EQ(1U, engine->droppedIdents.size());
    }
}

}  // namespace
}  // namespace mongo

