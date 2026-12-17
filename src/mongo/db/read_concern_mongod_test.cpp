// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/read_concern_mongod.h"

#include "mongo/bson/timestamp.h"
#include "mongo/db/rss/stub_persistence_provider.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/storage/storage_engine_mock.h"
#include "mongo/unittest/unittest.h"

namespace mongo {
namespace {

class WaitLastStableProvider : public rss::StubPersistenceProvider {
public:
    explicit WaitLastStableProvider(bool supportsWait) : _supportsWait(supportsWait) {}

    bool supportsWaitLastStableRecoveryTimestampForReadConcern() const override {
        return _supportsWait;
    }

private:
    bool _supportsWait;
};

class LastStableTimestampStorageEngine : public StorageEngineMock {
public:
    explicit LastStableTimestampStorageEngine(boost::optional<Timestamp> initialTs,
                                              boost::optional<Timestamp> tsAfterFlush)
        : _ts(initialTs), _tsAfterFlush(tsAfterFlush) {}

    boost::optional<Timestamp> getLastStableRecoveryTimestamp() const override {
        getCalls++;
        return _ts;
    }

    void flushAllFiles(OperationContext* opCtx, bool callerHoldsReadLock) override {
        flushCalls++;
        _ts = _tsAfterFlush;
    }

    mutable int getCalls = 0;
    int flushCalls = 0;

private:
    boost::optional<Timestamp> _ts;
    boost::optional<Timestamp> _tsAfterFlush;
};

class WaitForLastStableRecoveryTimestampTest : public ServiceContextTest {};

const Timestamp kAtClusterTime(100, 1);

TEST_F(WaitForLastStableRecoveryTimestampTest, SkipsWhenProviderDoesNotSupportWaiting) {
    auto opCtx = makeOperationContext();
    WaitLastStableProvider provider(/*supportsWait=*/false);
    // Would never satisfy the wait, so the call hangs unless it is skipped.
    LastStableTimestampStorageEngine engine(boost::none, boost::none);

    internal::waitForLastStableRecoveryTimestamp(opCtx.get(), provider, &engine, kAtClusterTime);

    EXPECT_EQ(engine.getCalls, 0);
    EXPECT_EQ(engine.flushCalls, 0);
}

TEST_F(WaitForLastStableRecoveryTimestampTest, DoesNotFlushWhenAlreadyAdvancedPastAtClusterTime) {
    auto opCtx = makeOperationContext();
    WaitLastStableProvider provider(/*supportsWait=*/true);
    LastStableTimestampStorageEngine engine(kAtClusterTime, kAtClusterTime);

    internal::waitForLastStableRecoveryTimestamp(opCtx.get(), provider, &engine, kAtClusterTime);

    EXPECT_EQ(engine.getCalls, 1);
    EXPECT_EQ(engine.flushCalls, 0);
}

TEST_F(WaitForLastStableRecoveryTimestampTest, FlushesAndWaitsWhenBehindAtClusterTime) {
    auto opCtx = makeOperationContext();
    WaitLastStableProvider provider(/*supportsWait=*/true);
    LastStableTimestampStorageEngine engine(Timestamp(99, 1), Timestamp(101, 1));

    internal::waitForLastStableRecoveryTimestamp(opCtx.get(), provider, &engine, kAtClusterTime);

    EXPECT_EQ(engine.flushCalls, 1);
    EXPECT_GE(engine.getCalls, 2);
}

TEST_F(WaitForLastStableRecoveryTimestampTest, FlushesAndWaitsWhenNoStableTimestampYet) {
    auto opCtx = makeOperationContext();
    WaitLastStableProvider provider(/*supportsWait=*/true);
    LastStableTimestampStorageEngine engine(boost::none, kAtClusterTime);

    internal::waitForLastStableRecoveryTimestamp(opCtx.get(), provider, &engine, kAtClusterTime);

    EXPECT_EQ(engine.flushCalls, 1);
}

}  // namespace
}  // namespace mongo
