// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/s/query/exec/cluster_cursor_manager.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/api_parameters.h"
#include "mongo/db/curop.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/end_of_transaction_rebuild_state.h"
#include "mongo/db/query/query_settings/query_settings_context.h"
#include "mongo/db/query/query_settings/query_settings_context_test_util.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/session/logical_session_cache.h"
#include "mongo/db/session/logical_session_cache_noop.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/s/query/exec/cluster_client_cursor_mock.h"
#include "mongo/s/query/exec/cluster_query_result.h"
#include "mongo/s/query/exec/collect_query_stats_mongos.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/clock_source_mock.h"
#include "mongo/util/duration.h"

#include <iterator>
#include <list>
#include <variant>
#include <vector>

#include <absl/container/node_hash_set.h>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

using unittest::assertGet;

const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.collection");

class ClusterCursorManagerTest : public ServiceContextTest {
protected:
    void setUp() override {
        ServiceContextTest::setUp();
        _opCtx = makeOperationContext();
        LogicalSessionCache::set(getServiceContext(), std::make_unique<LogicalSessionCacheNoop>());
    }

    ~ClusterCursorManagerTest() override {
        _manager.shutdown(_opCtx.get());
    }

    /**
     * Returns an unowned pointer to the manager owned by this test fixture.
     */
    ClusterCursorManager* getManager() {
        return &_manager;
    }

    /**
     * Returns an unowned pointer to the mock clock source owned by this test fixture.
     */
    ClockSourceMock* getClockSource() {
        return &_clockSourceMock;
    }

    ClusterCursorManager::OpenCursorStats stats() {
        return getManager()->getOpenCursorStats();
    }

    /**
     * Returns an unowned pointer to the OperationContext owned by this test fixture.
     */
    OperationContext* getOperationContext() {
        return _opCtx.get();
    }

    /**
     * Allocates a mock cursor, which can be used with the 'isMockCursorKilled' method below.
     */
    std::unique_ptr<ClusterClientCursorMock> allocateMockCursor(
        boost::optional<LogicalSessionId> lsid = boost::none,
        boost::optional<TxnNumber> txnNumber = boost::none,
        bool isChangeStreamCursor = false) {
        // Allocate a new boolean to our list to track when this cursor is killed.
        _cursorKilledFlags.push_back(false);

        // Allocate and return a cursor with a kill callback that sets the cursor's killed flag in
        // our list.  Note that it is safe to capture the kill flag in our list by reference
        // (std::list<>::push_back() does not invalidate references, and our list outlives the
        // manager).
        bool& killedFlag = _cursorKilledFlags.back();
        return std::make_unique<ClusterClientCursorMock>(
            std::move(lsid),
            std::move(txnNumber),
            [&killedFlag]() { killedFlag = true; },
            isChangeStreamCursor);
    }

    /**
     * Returns whether or not the i-th allocated cursor been killed.  'i' should be zero-indexed,
     * i.e. the initial allocated cursor can be checked for a kill with 'isMockCursorKilled(0)'.
     */
    bool isMockCursorKilled(size_t i) const {
        invariant(i < _cursorKilledFlags.size());
        return *std::next(_cursorKilledFlags.begin(), i);
    }

    void killCursorFromDifferentOpCtx(CursorId cursorId) {
        // Set up another client to kill the cursor.
        auto killCursorClient = getServiceContext()->getService()->makeClient("killCursorClient");
        auto killCursorOpCtx = killCursorClient->makeOperationContext();
        AlternativeClientRegion acr(killCursorClient);
        ASSERT_OK(getManager()->killCursor(killCursorOpCtx.get(), cursorId));
    }

    static AuthzCheckFn successAuthChecker;
    static AuthzCheckFn failAuthChecker;
    static ReleaseMemoryAuthzCheckFn successReleaseMemoryAuthChecker;
    static ReleaseMemoryAuthzCheckFn failReleaseMemoryAuthChecker;
    static KillCursorAuthzCheckFn successKillCursorAuthChecker;
    static KillCursorAuthzCheckFn failKillCursorAuthChecker;

private:
    // List of flags representing whether our allocated cursors have been killed yet.  The value of
    // the flag is true iff the cursor has been killed.
    //
    // We use std::list<> for this member (instead of std::vector<>, for example) so that we can
    // keep references that don't get invalidated as the list grows.
    std::list<bool> _cursorKilledFlags;
    ClockSourceMock _clockSourceMock;
    ClusterCursorManager _manager{&_clockSourceMock};
    ServiceContext::UniqueOperationContext _opCtx;
};

AuthzCheckFn ClusterCursorManagerTest::successAuthChecker = [](AuthzCheckFnInputType) -> Status {
    return Status::OK();
};
AuthzCheckFn ClusterCursorManagerTest::failAuthChecker = [](AuthzCheckFnInputType) -> Status {
    return {ErrorCodes::Unauthorized, "Unauthorized"};
};

ReleaseMemoryAuthzCheckFn ClusterCursorManagerTest::successReleaseMemoryAuthChecker =
    [](ReleaseMemoryAuthzCheckFnInputType) -> Status {
    return Status::OK();
};
ReleaseMemoryAuthzCheckFn ClusterCursorManagerTest::failReleaseMemoryAuthChecker =
    [](ReleaseMemoryAuthzCheckFnInputType) -> Status {
    return {ErrorCodes::Unauthorized, "Unauthorized"};
};

KillCursorAuthzCheckFn ClusterCursorManagerTest::successKillCursorAuthChecker =
    [](KillCursorAuthzCheckFnInputType) -> Status {
    return Status::OK();
};
KillCursorAuthzCheckFn ClusterCursorManagerTest::failKillCursorAuthChecker =
    [](KillCursorAuthzCheckFnInputType) -> Status {
    return {ErrorCodes::Unauthorized, "Unauthorized"};
};

// Test that registering a cursor and checking it out returns a pin to the same cursor.
TEST_F(ClusterCursorManagerTest, RegisterCursor) {
    auto cursor = allocateMockCursor();
    cursor->queueResult(BSON("a" << 1));
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               std::move(cursor),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(pinnedCursor.getStatus());
    auto nextResult = pinnedCursor.getValue()->next();
    ASSERT_OK(nextResult.getStatus());
    ASSERT(nextResult.getValue().getResult());
    ASSERT_BSONOBJ_EQ(BSON("a" << 1), *nextResult.getValue().getResult());
    nextResult = pinnedCursor.getValue()->next();
    ASSERT_OK(nextResult.getStatus());
    ASSERT_TRUE(nextResult.getValue().isEOF());
}

// Test that registering a cursor returns a non-zero cursor id.
TEST_F(ClusterCursorManagerTest, RegisterCursorReturnsNonZeroId) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    ASSERT_NE(0, cursorId);
}

// A forced cursor id set by an end-of-transaction rebuild is used by the next registration, then
// cleared.
TEST_F(ClusterCursorManagerTest, RegisterCursorUsesForcedCursorIdForBackfill) {
    const CursorId forcedId = 123456789;
    setForcedCursorId(getOperationContext(), forcedId);
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    ASSERT_EQ(forcedId, cursorId);

    // The override is consumed: the next registration allocates a fresh id.
    auto nextCursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    ASSERT_NE(forcedId, nextCursorId);
}

// A forced cursor id can be cleared before it is consumed, so an override from a rebuild that
// registers no cursor does not leak into an unrelated later registration.
TEST_F(ClusterCursorManagerTest, ClearForcedCursorIdForBackfill) {
    const CursorId forcedId = 123456789;
    setForcedCursorId(getOperationContext(), forcedId);
    clearForcedCursorId(getOperationContext());

    // The cleared override must not be used: the next registration allocates a fresh id.
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    ASSERT_NE(forcedId, cursorId);
}

// A cursor id stays registered during an in-place rebuild: the rebuild's forced-id registration
// reuses the placeholder left by detachCursorKeepingEntry rather than treating it as not-found.
TEST_F(ClusterCursorManagerTest, RebuildPlaceholderKeepsCursorIdRegistered) {
    auto original = allocateMockCursor();
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               std::move(original),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinned = assertGet(
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker));

    // Detach the cursor for a transparent rebuild: the id stays registered, marked in-use.
    pinned.detachCursorKeepingEntry();

    // The id is still known to the manager: a concurrent getMore sees it as in-use, not not-found.
    auto inUse = getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_EQ(ErrorCodes::CursorInUse, inUse.getStatus().code());

    // The rebuild re-registers under the same id, replacing the placeholder.
    setForcedCursorId(getOperationContext(), cursorId);
    auto replacement = allocateMockCursor();
    replacement->queueResult(BSON("b" << 1));
    auto replacementId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               std::move(replacement),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    ASSERT_EQ(cursorId, replacementId);

    auto pinnedReplacement = assertGet(
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker));
    auto nextResult = pinnedReplacement->next();
    ASSERT_OK(nextResult.getStatus());
    ASSERT(nextResult.getValue().getResult());
    ASSERT_BSONOBJ_EQ(BSON("b" << 1), *nextResult.getValue().getResult());
}

// A transparent rebuild replaces the placeholder in place under the same id. The replacement
// continues the same logical cursor, so it must keep the placeholder's identity (the client that
// opened the stream and the operation that created the cursor) instead of being relabeled with the
// rebuilding getMore's identity. Otherwise internal cleanup that targets the original operation key
// ('_killOperations') or the originating client (disconnect cleanup) no longer finds the cursor.
TEST_F(ClusterCursorManagerTest, RebuildPreservesPlaceholderIdentity) {
    // The aggregate that opens the stream runs on its own client with its own operation key.
    auto openerClient = getServiceContext()->getService()->makeClient("opener");
    auto openerOpCtx = openerClient->makeOperationContext();
    const auto openerOpKey = UUID::gen();
    openerOpCtx->setOperationKey(openerOpKey);

    CursorId cursorId;
    {
        AlternativeClientRegion acr(openerClient);
        cursorId =
            assertGet(getManager()->registerCursor(openerOpCtx.get(),
                                                   allocateMockCursor(),
                                                   nss,
                                                   ClusterCursorManager::CursorType::SingleTarget,
                                                   ClusterCursorManager::CursorLifetime::Mortal,
                                                   boost::none));
    }

    // A later getMore on a different client with a different operation key triggers the rebuild.
    auto getMoreClient = getServiceContext()->getService()->makeClient("getMore");
    auto getMoreOpCtx = getMoreClient->makeOperationContext();
    const auto getMoreOpKey = UUID::gen();
    getMoreOpCtx->setOperationKey(getMoreOpKey);

    {
        AlternativeClientRegion acr(getMoreClient);
        auto pinned = assertGet(
            getManager()->checkOutCursor(cursorId, getMoreOpCtx.get(), successAuthChecker));

        // The getMore detaches the cursor for the rebuild, leaving a placeholder in-use by itself.
        pinned.detachCursorKeepingEntry();

        setForcedCursorId(getMoreOpCtx.get(), cursorId);
        ASSERT_EQ(
            cursorId,
            assertGet(getManager()->registerCursor(getMoreOpCtx.get(),
                                                   allocateMockCursor(),
                                                   nss,
                                                   ClusterCursorManager::CursorType::SingleTarget,
                                                   ClusterCursorManager::CursorLifetime::Mortal,
                                                   boost::none)));
    }

    // The replacement must carry the placeholder's identity, not the rebuilding getMore's. Use
    // 'killCursorsSatisfying' to inspect the entry without removing it (the predicate returns
    // false).
    boost::optional<OperationKey> observedOpKey;
    boost::optional<UUID> observedClientUuid;
    getManager()->killCursorsSatisfying(
        getOperationContext(), [&](CursorId id, const ClusterCursorManager::CursorEntry& entry) {
            if (id == cursorId) {
                observedOpKey = entry.getOperationKey();
                observedClientUuid = entry.originatingClientUuid();
            }
            return false;
        });
    ASSERT_TRUE(observedOpKey.has_value());
    ASSERT_EQ(openerOpKey, *observedOpKey);
    ASSERT_TRUE(observedClientUuid.has_value());
    ASSERT_EQ(openerClient->getUUID(), *observedClientUuid);
}

// When a rebuild registers its replacement but the getMore fails before pinning it, the replacement
// must not be left registered: the client was told the getMore failed and change stream cursors are
// not timed out, so the failure path must clean it up.
TEST_F(ClusterCursorManagerTest, FailedRebuildCheckoutDoesNotLeakReplacementCursor) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinned = assertGet(
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker));

    // The getMore detaches the cursor for a transparent rebuild.
    pinned.detachCursorKeepingEntry();

    // The rebuild registers a replacement under the same id, but the getMore then fails before it
    // can pin the replacement (e.g. a racing getMore, an interrupt, or a vivify error).
    setForcedCursorId(getOperationContext(), cursorId);
    auto replacementId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    ASSERT_EQ(cursorId, replacementId);

    // The getMore's failure path runs.
    getManager()->removeDetachedPlaceholder(getOperationContext(), cursorId);

    // The replacement must not be left registered.
    auto leaked = getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_EQ(ErrorCodes::CursorNotFound, leaked.getStatus().code());
}

// When a concurrent getMore pins and returns the replacement before the rebuilding getMore's
// cleanup runs, the cleanup must not kill it: the replacement is owned by the concurrent getMore.
TEST_F(ClusterCursorManagerTest, RebuildCleanupKeepsReplacementPinnedByAnotherOperation) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinned = assertGet(
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker));

    // The rebuilding getMore detaches the cursor and registers a replacement under the same id.
    pinned.detachCursorKeepingEntry();
    setForcedCursorId(getOperationContext(), cursorId);
    auto replacementId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    ASSERT_EQ(cursorId, replacementId);

    // A concurrent getMore from a different operation pins the replacement and returns it.
    auto otherClient = getServiceContext()->getService()->makeClient("otherGetMore");
    auto otherOpCtx = otherClient->makeOperationContext();
    {
        AlternativeClientRegion acr(otherClient);
        auto otherPinned =
            assertGet(getManager()->checkOutCursor(cursorId, otherOpCtx.get(), successAuthChecker));
        otherPinned.returnCursor(ClusterCursorManager::CursorState::NotExhausted);
    }

    // The rebuilding getMore fails and runs its cleanup.
    getManager()->removeDetachedPlaceholder(getOperationContext(), cursorId);

    // The replacement the concurrent getMore returned must survive and stay usable.
    ASSERT_FALSE(isMockCursorKilled(1));
    auto stillRegistered =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(stillRegistered.getStatus());
}

// A kill that arrives during a rebuild must not be lost when a concurrent getMore from the same
// owner adopts the replacement before the rebuilder re-pins it. The kill interrupts the rebuilder,
// but the replacement is a fresh entry with no memory of the interruption, so the rebuilder's
// post-pin kill-pending check never runs once its re-checkout loses the race. The kill must be
// recorded on the entry so whoever returns the replacement closes it.
TEST_F(ClusterCursorManagerTest, KillDuringRebuildNotLostWhenConcurrentGetMoreAdoptsReplacement) {
    auto rebuilderClient = getServiceContext()->getService()->makeClient("rebuilder");
    auto rebuilderOpCtx = rebuilderClient->makeOperationContext();

    CursorId cursorId;
    {
        AlternativeClientRegion acr(rebuilderClient);
        cursorId =
            assertGet(getManager()->registerCursor(rebuilderOpCtx.get(),
                                                   allocateMockCursor(),
                                                   nss,
                                                   ClusterCursorManager::CursorType::SingleTarget,
                                                   ClusterCursorManager::CursorLifetime::Mortal,
                                                   boost::none));
    }

    // The rebuilder detaches the cursor, leaving an in-use placeholder.
    {
        AlternativeClientRegion acr(rebuilderClient);
        auto pinned = assertGet(
            getManager()->checkOutCursor(cursorId, rebuilderOpCtx.get(), successAuthChecker));
        pinned.detachCursorKeepingEntry();
    }

    // A kill arrives during the rebuild: it interrupts the operation holding the placeholder.
    killCursorFromDifferentOpCtx(cursorId);
    ASSERT_TRUE(rebuilderOpCtx->isKillPending());

    // The rebuild completes and registers its replacement under the same id.
    {
        AlternativeClientRegion acr(rebuilderClient);
        setForcedCursorId(rebuilderOpCtx.get(), cursorId);
        ASSERT_EQ(
            cursorId,
            assertGet(getManager()->registerCursor(rebuilderOpCtx.get(),
                                                   allocateMockCursor(),
                                                   nss,
                                                   ClusterCursorManager::CursorType::SingleTarget,
                                                   ClusterCursorManager::CursorLifetime::Mortal,
                                                   boost::none)));
    }

    // A concurrent getMore from the same owner adopts the replacement before the rebuilder re-pins.
    auto getMoreClient = getServiceContext()->getService()->makeClient("concurrentGetMore");
    auto getMoreOpCtx = getMoreClient->makeOperationContext();
    ClusterCursorManager::PinnedCursor pinnedByGetMore;
    {
        AlternativeClientRegion acr(getMoreClient);
        pinnedByGetMore = assertGet(
            getManager()->checkOutCursor(cursorId, getMoreOpCtx.get(), successAuthChecker));
    }

    // The rebuilder's failed-checkout cleanup runs while the concurrent getMore holds the
    // replacement.
    {
        AlternativeClientRegion acr(rebuilderClient);
        getManager()->removeDetachedPlaceholder(rebuilderOpCtx.get(), cursorId);
    }

    // The concurrent getMore returns the replacement. The kill must still be honored, so the cursor
    // must not remain registered.
    {
        AlternativeClientRegion acr(getMoreClient);
        pinnedByGetMore.returnCursor(ClusterCursorManager::CursorState::NotExhausted);
    }
    auto leaked = getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_EQ(ErrorCodes::CursorNotFound, leaked.getStatus().code());
}

// The same as above, but the concurrent getMore returns the replacement before the rebuilder's
// cleanup runs, and the concurrent operation is itself a rebuild that replaces the entry under the
// same id. The recorded kill must propagate through the second rebuild's replacement.
TEST_F(ClusterCursorManagerTest, KillDuringRebuildNotLostWhenConcurrentRebuildReplacesCursor) {
    auto rebuilderClient = getServiceContext()->getService()->makeClient("rebuilder");
    auto rebuilderOpCtx = rebuilderClient->makeOperationContext();

    CursorId cursorId;
    {
        AlternativeClientRegion acr(rebuilderClient);
        cursorId =
            assertGet(getManager()->registerCursor(rebuilderOpCtx.get(),
                                                   allocateMockCursor(),
                                                   nss,
                                                   ClusterCursorManager::CursorType::SingleTarget,
                                                   ClusterCursorManager::CursorLifetime::Mortal,
                                                   boost::none));
    }

    // The rebuilder detaches the cursor and a kill arrives while it holds the placeholder.
    {
        AlternativeClientRegion acr(rebuilderClient);
        auto pinned = assertGet(
            getManager()->checkOutCursor(cursorId, rebuilderOpCtx.get(), successAuthChecker));
        pinned.detachCursorKeepingEntry();
    }
    killCursorFromDifferentOpCtx(cursorId);
    ASSERT_TRUE(rebuilderOpCtx->isKillPending());

    // The rebuilder registers its replacement R_A under the same id.
    {
        AlternativeClientRegion acr(rebuilderClient);
        setForcedCursorId(rebuilderOpCtx.get(), cursorId);
        ASSERT_EQ(
            cursorId,
            assertGet(getManager()->registerCursor(rebuilderOpCtx.get(),
                                                   allocateMockCursor(),
                                                   nss,
                                                   ClusterCursorManager::CursorType::SingleTarget,
                                                   ClusterCursorManager::CursorLifetime::Mortal,
                                                   boost::none)));
    }

    // A second getMore takes R_A over, detaches it for its own rebuild, and registers R_B under the
    // same id. The recorded kill must carry across both replacements.
    auto otherClient = getServiceContext()->getService()->makeClient("otherRebuilder");
    auto otherOpCtx = otherClient->makeOperationContext();
    {
        AlternativeClientRegion acr(otherClient);
        auto pinned =
            assertGet(getManager()->checkOutCursor(cursorId, otherOpCtx.get(), successAuthChecker));
        pinned.detachCursorKeepingEntry();
        setForcedCursorId(otherOpCtx.get(), cursorId);
        ASSERT_EQ(
            cursorId,
            assertGet(getManager()->registerCursor(otherOpCtx.get(),
                                                   allocateMockCursor(),
                                                   nss,
                                                   ClusterCursorManager::CursorType::SingleTarget,
                                                   ClusterCursorManager::CursorLifetime::Mortal,
                                                   boost::none)));
    }

    // The first rebuilder's cleanup must not remove the second rebuilder's replacement.
    {
        AlternativeClientRegion acr(rebuilderClient);
        getManager()->removeDetachedPlaceholder(rebuilderOpCtx.get(), cursorId);
    }

    // The second rebuilder pins R_B and returns it as still-open; the recorded kill must close it.
    {
        AlternativeClientRegion acr(otherClient);
        auto pinned =
            assertGet(getManager()->checkOutCursor(cursorId, otherOpCtx.get(), successAuthChecker));
        ASSERT_TRUE(pinned.returnCursor(ClusterCursorManager::CursorState::NotExhausted));
    }
    auto leaked = getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_EQ(ErrorCodes::CursorNotFound, leaked.getStatus().code());
}

// When a rebuild fails after 'releaseMemory' pinned and returned the replacement, the cleanup must
// still remove it: 'releaseMemory' only touches the cursor without taking it over.
TEST_F(ClusterCursorManagerTest, RebuildCleanupRemovesReplacementTouchedOnlyByReleaseMemory) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinned = assertGet(
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker));

    // The rebuilding getMore detaches the cursor and registers a replacement under the same id.
    pinned.detachCursorKeepingEntry();
    setForcedCursorId(getOperationContext(), cursorId);
    auto replacementId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    ASSERT_EQ(cursorId, replacementId);

    // 'releaseMemory' from a different operation pins the replacement and returns it without
    // taking it over for serving.
    auto otherClient = getServiceContext()->getService()->makeClient("releaseMemory");
    auto otherOpCtx = otherClient->makeOperationContext();
    {
        AlternativeClientRegion acr(otherClient);
        auto otherPinned =
            assertGet(getManager()->checkOutCursor(cursorId,
                                                   otherOpCtx.get(),
                                                   successReleaseMemoryAuthChecker,
                                                   ClusterCursorManager::AuthCheck::kCheckSession,
                                                   "releaseMemory",
                                                   /*pinsSinceRegistration=*/false));
        // The rebuild has not failed yet, so nothing has marked the replacement for removal and
        // this return leaves it registered.
        ASSERT_FALSE(otherPinned.returnCursor(ClusterCursorManager::CursorState::NotExhausted));
    }

    // The rebuilding getMore fails and runs its cleanup.
    getManager()->removeDetachedPlaceholder(getOperationContext(), cursorId);

    // The replacement must not be left registered.
    auto leaked = getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_EQ(ErrorCodes::CursorNotFound, leaked.getStatus().code());
}

// When a rebuild fails while 'releaseMemory' is still using the replacement, the cleanup must
// arrange for it to be removed when 'releaseMemory' returns it rather than left registered.
TEST_F(ClusterCursorManagerTest, RebuildCleanupRemovesReplacementOnReleaseMemoryReturn) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinned = assertGet(
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker));

    // The rebuilding getMore detaches the cursor and registers a replacement under the same id.
    pinned.detachCursorKeepingEntry();
    setForcedCursorId(getOperationContext(), cursorId);
    auto replacementId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    ASSERT_EQ(cursorId, replacementId);

    // 'releaseMemory' from a different operation pins the replacement and keeps it pinned.
    auto otherClient = getServiceContext()->getService()->makeClient("releaseMemory");
    auto otherOpCtx = otherClient->makeOperationContext();
    ClusterCursorManager::PinnedCursor otherPinned;
    {
        AlternativeClientRegion acr(otherClient);
        otherPinned =
            assertGet(getManager()->checkOutCursor(cursorId,
                                                   otherOpCtx.get(),
                                                   successReleaseMemoryAuthChecker,
                                                   ClusterCursorManager::AuthCheck::kCheckSession,
                                                   "releaseMemory",
                                                   /*pinsSinceRegistration=*/false));
    }

    // The rebuilding getMore fails and runs its cleanup while the replacement is still pinned.
    getManager()->removeDetachedPlaceholder(getOperationContext(), cursorId);

    // Once 'releaseMemory' returns the replacement, it must not be left registered: the cleanup
    // marked it for removal, so this return destroys it.
    {
        AlternativeClientRegion acr(otherClient);
        ASSERT_TRUE(otherPinned.returnCursor(ClusterCursorManager::CursorState::NotExhausted));
    }
    auto leaked = getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_EQ(ErrorCodes::CursorNotFound, leaked.getStatus().code());
}

// Two getMores rebuild the same change stream concurrently. The first getMore's rebuild registers
// its replacement R_A; a second getMore takes R_A over, detaches it, and registers its own
// replacement R_B under the same id. When the first getMore's failed-checkout cleanup then runs, it
// must not kill R_B: the entry belongs to the second getMore, not to the failed rebuild.
TEST_F(ClusterCursorManagerTest, RebuildCleanupDoesNotKillConcurrentFreshReplacement) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedA = assertGet(
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker));

    // Op A detaches and registers its replacement R_A under the same id.
    pinnedA.detachCursorKeepingEntry();
    setForcedCursorId(getOperationContext(), cursorId);
    ASSERT_EQ(cursorId,
              assertGet(getManager()->registerCursor(getOperationContext(),
                                                     allocateMockCursor(),
                                                     nss,
                                                     ClusterCursorManager::CursorType::SingleTarget,
                                                     ClusterCursorManager::CursorLifetime::Mortal,
                                                     boost::none)));

    // Op B checks out R_A and detaches it for its own rebuild.
    auto otherClient = getServiceContext()->getService()->makeClient("otherGetMore");
    auto otherOpCtx = otherClient->makeOperationContext();
    {
        AlternativeClientRegion acr(otherClient);
        auto pinnedB =
            assertGet(getManager()->checkOutCursor(cursorId, otherOpCtx.get(), successAuthChecker));
        pinnedB.detachCursorKeepingEntry();
    }

    // Op B registers its fresh replacement R_B under the same id.
    {
        AlternativeClientRegion acr(otherClient);
        setForcedCursorId(otherOpCtx.get(), cursorId);
        ASSERT_EQ(
            cursorId,
            assertGet(getManager()->registerCursor(otherOpCtx.get(),
                                                   allocateMockCursor(),
                                                   nss,
                                                   ClusterCursorManager::CursorType::SingleTarget,
                                                   ClusterCursorManager::CursorLifetime::Mortal,
                                                   boost::none)));
    }

    // Op A's failed-checkout cleanup runs after Op B registered R_B. It must not kill R_B.
    getManager()->removeDetachedPlaceholder(getOperationContext(), cursorId);
    ASSERT_FALSE(isMockCursorKilled(2));

    // Op B must still be able to pin its replacement.
    {
        AlternativeClientRegion acr(otherClient);
        auto stillRegistered =
            getManager()->checkOutCursor(cursorId, otherOpCtx.get(), successAuthChecker);
        ASSERT_OK(stillRegistered.getStatus());
    }
}

// A concurrent getMore's rebuild registers its replacement R_B, then 'releaseMemory' checks it out
// without taking it over. When the first getMore's failed-checkout cleanup runs while
// 'releaseMemory' still holds R_B, the cleanup must not mark R_B for removal: the entry belongs to
// the second getMore, so returning it from 'releaseMemory' must leave it registered and usable.
TEST_F(ClusterCursorManagerTest, RebuildCleanupDoesNotMarkConcurrentFreshReplacement) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedA = assertGet(
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker));

    // Op A detaches and registers its replacement R_A under the same id.
    pinnedA.detachCursorKeepingEntry();
    setForcedCursorId(getOperationContext(), cursorId);
    ASSERT_EQ(cursorId,
              assertGet(getManager()->registerCursor(getOperationContext(),
                                                     allocateMockCursor(),
                                                     nss,
                                                     ClusterCursorManager::CursorType::SingleTarget,
                                                     ClusterCursorManager::CursorLifetime::Mortal,
                                                     boost::none)));

    // Op B checks out R_A, detaches it for its own rebuild, and registers R_B under the same id.
    auto otherClient = getServiceContext()->getService()->makeClient("otherGetMore");
    auto otherOpCtx = otherClient->makeOperationContext();
    {
        AlternativeClientRegion acr(otherClient);
        auto pinnedB =
            assertGet(getManager()->checkOutCursor(cursorId, otherOpCtx.get(), successAuthChecker));
        pinnedB.detachCursorKeepingEntry();
        setForcedCursorId(otherOpCtx.get(), cursorId);
        auto replacementId =
            assertGet(getManager()->registerCursor(otherOpCtx.get(),
                                                   allocateMockCursor(),
                                                   nss,
                                                   ClusterCursorManager::CursorType::SingleTarget,
                                                   ClusterCursorManager::CursorLifetime::Mortal,
                                                   boost::none));
        ASSERT_EQ(cursorId, replacementId);
    }

    // 'releaseMemory' from yet another operation checks out R_B without taking it over and keeps
    // it pinned while the rebuilding getMore's cleanup runs.
    auto releaseClient = getServiceContext()->getService()->makeClient("releaseMemory");
    auto releaseOpCtx = releaseClient->makeOperationContext();
    ClusterCursorManager::PinnedCursor released;
    {
        AlternativeClientRegion acr(releaseClient);
        released =
            assertGet(getManager()->checkOutCursor(cursorId,
                                                   releaseOpCtx.get(),
                                                   successReleaseMemoryAuthChecker,
                                                   ClusterCursorManager::AuthCheck::kCheckSession,
                                                   "releaseMemory",
                                                   /*pinsSinceRegistration=*/false));
    }

    // Op A's failed-checkout cleanup runs while 'releaseMemory' holds R_B.
    getManager()->removeDetachedPlaceholder(getOperationContext(), cursorId);

    // Returning R_B from 'releaseMemory' must leave it registered: the cleanup must not have marked
    // the second getMore's replacement for removal.
    {
        AlternativeClientRegion acr(releaseClient);
        ASSERT_FALSE(released.returnCursor(ClusterCursorManager::CursorState::NotExhausted));
    }

    // Op B must still be able to pin its replacement.
    ASSERT_FALSE(isMockCursorKilled(2));
    {
        AlternativeClientRegion acr(otherClient);
        auto stillRegistered =
            getManager()->checkOutCursor(cursorId, otherOpCtx.get(), successAuthChecker);
        ASSERT_OK(stillRegistered.getStatus());
    }
}

// Test that checking out a cursor returns a pin to the correct cursor.
TEST_F(ClusterCursorManagerTest, CheckOutCursorBasic) {
    auto cursor = allocateMockCursor();
    cursor->queueResult(BSON("a" << 1));
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               std::move(cursor),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto checkedOutCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(checkedOutCursor.getStatus());
    ASSERT_EQ(cursorId, checkedOutCursor.getValue().getCursorId());
    auto nextResult = checkedOutCursor.getValue()->next();
    ASSERT_OK(nextResult.getStatus());
    ASSERT(nextResult.getValue().getResult());
    ASSERT_BSONOBJ_EQ(BSON("a" << 1), *nextResult.getValue().getResult());
    nextResult = checkedOutCursor.getValue()->next();
    ASSERT_OK(nextResult.getStatus());
    ASSERT_TRUE(nextResult.getValue().isEOF());
}

// Test that checking out a cursor without query knob overrides clears stale overrides left on the
// operation by an earlier checkout.
TEST_F(ClusterCursorManagerTest, CheckOutCursorClearsStaleQuerySettings) {
    using namespace mongo::query_settings::query_settings_details;

    query_settings::QuerySettingsGuardForTest staleSettings(getOperationContext(),
                                                            BSON("queryFramework" << "classic"));
    ASSERT_TRUE(std::holds_alternative<query_settings::QuerySettings>(
        getQuerySettingsStateForOp(getOperationContext())));

    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor = assertGet(
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker));

    ASSERT_TRUE(std::holds_alternative<Empty>(getQuerySettingsStateForOp(getOperationContext())));
}

// Test that checking out a cursor returns a pin to the correct cursor, when multiple cursors are
// registered.
TEST_F(ClusterCursorManagerTest, CheckOutCursorMultipleCursors) {
    const int numCursors = 10;
    std::vector<CursorId> cursorIds(numCursors);
    for (int i = 0; i < numCursors; ++i) {
        auto cursor = allocateMockCursor();
        cursor->queueResult(BSON("a" << i));
        cursorIds[i] =
            assertGet(getManager()->registerCursor(getOperationContext(),
                                                   std::move(cursor),
                                                   nss,
                                                   ClusterCursorManager::CursorType::SingleTarget,
                                                   ClusterCursorManager::CursorLifetime::Mortal,
                                                   boost::none));
    }
    for (int i = 0; i < numCursors; ++i) {
        auto pinnedCursor =
            getManager()->checkOutCursor(cursorIds[i], getOperationContext(), successAuthChecker);
        ASSERT_OK(pinnedCursor.getStatus());
        auto nextResult = pinnedCursor.getValue()->next();
        ASSERT_OK(nextResult.getStatus());
        ASSERT(nextResult.getValue().getResult());
        ASSERT_BSONOBJ_EQ(BSON("a" << i), *nextResult.getValue().getResult());
        nextResult = pinnedCursor.getValue()->next();
        ASSERT_OK(nextResult.getStatus());
        ASSERT_TRUE(nextResult.getValue().isEOF());
    }
}

// Test that checking out a pinned cursor returns an error with code ErrorCodes::CursorInUse.
TEST_F(ClusterCursorManagerTest, CheckOutCursorPinned) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(pinnedCursor.getStatus());
    ASSERT_EQ(ErrorCodes::CursorInUse,
              getManager()
                  ->checkOutCursor(cursorId, getOperationContext(), successAuthChecker)
                  .getStatus());
}

// Test that checking out a killed cursor returns an error with code ErrorCodes::CursorNotFound.
TEST_F(ClusterCursorManagerTest, CheckOutCursorKilled) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    killCursorFromDifferentOpCtx(cursorId);
    ASSERT_EQ(ErrorCodes::CursorNotFound,
              getManager()
                  ->checkOutCursor(cursorId, getOperationContext(), successAuthChecker)
                  .getStatus());
}

// Test that checking out an unknown cursor returns an error with code ErrorCodes::CursorNotFound.
TEST_F(ClusterCursorManagerTest, CheckOutCursorUnknown) {
    ASSERT_EQ(ErrorCodes::CursorNotFound,
              getManager()->checkOutCursor(5, nullptr, successAuthChecker).getStatus());
}

// Test that checking out a unknown cursor returns an error with code ErrorCodes::CursorNotFound,
// even if there is an existing cursor with the same namespace but a different cursor id.
TEST_F(ClusterCursorManagerTest, CheckOutCursorWrongCursorId) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    ASSERT_EQ(ErrorCodes::CursorNotFound,
              getManager()
                  ->checkOutCursor(cursorId + 1, getOperationContext(), successAuthChecker)
                  .getStatus());
}

// Test that checking out a cursor updates the 'last active' time associated with the cursor to the
// current time.
TEST_F(ClusterCursorManagerTest, CheckOutCursorUpdateActiveTime) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    Date_t cursorRegistrationTime = getClockSource()->now();
    getClockSource()->advance(Milliseconds(1));
    auto checkedOutCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(checkedOutCursor.getStatus());
    checkedOutCursor.getValue().returnCursor(ClusterCursorManager::CursorState::NotExhausted);
    getManager()->killMortalCursorsInactiveSince(getOperationContext(), cursorRegistrationTime);
    ASSERT(!isMockCursorKilled(0));
}

TEST_F(ClusterCursorManagerTest, CheckOutCursorAuthFails) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto checkedOutCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), failAuthChecker);
    ASSERT_EQ(checkedOutCursor.getStatus(), ErrorCodes::Unauthorized);
}


// Test that checking in a cursor updates the 'last active' time associated with the cursor to the
// current time.
TEST_F(ClusterCursorManagerTest, ReturnCursorUpdateActiveTime) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    Date_t cursorCheckOutTime = getClockSource()->now();
    auto checkedOutCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(checkedOutCursor.getStatus());
    getClockSource()->advance(Milliseconds(1));
    checkedOutCursor.getValue().returnCursor(ClusterCursorManager::CursorState::NotExhausted);
    getManager()->killMortalCursorsInactiveSince(getOperationContext(), cursorCheckOutTime);
    ASSERT(!isMockCursorKilled(0));
}

// Test that killing a pinned cursor by id successfully kills the cursor.
TEST_F(ClusterCursorManagerTest, KillUnpinnedCursorBasic) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    killCursorFromDifferentOpCtx(cursorId);
    ASSERT(isMockCursorKilled(0));
}

// Test that killing a pinned cursor by id successfully kills the cursor.
TEST_F(ClusterCursorManagerTest, KillPinnedCursorBasic) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(pinnedCursor.getStatus());
    killCursorFromDifferentOpCtx(pinnedCursor.getValue().getCursorId());

    // When the cursor is pinned the operation which checked out the cursor should be interrupted.
    ASSERT_EQ(getOperationContext()->checkForInterruptNoAssert(), ErrorCodes::CursorKilled);

    ASSERT(!isMockCursorKilled(0));
    pinnedCursor.getValue().returnCursor(ClusterCursorManager::CursorState::NotExhausted);
    ASSERT(isMockCursorKilled(0));
}

// Test that killing a cursor by id successfully kills the correct cursor, when multiple cursors are
// registered.
TEST_F(ClusterCursorManagerTest, KillCursorMultipleCursors) {
    const size_t numCursors = 10;
    std::vector<CursorId> cursorIds(numCursors);
    // Register cursors and populate 'cursorIds' with the returned cursor ids.
    for (size_t i = 0; i < numCursors; ++i) {
        cursorIds[i] =
            assertGet(getManager()->registerCursor(getOperationContext(),
                                                   allocateMockCursor(),
                                                   nss,
                                                   ClusterCursorManager::CursorType::SingleTarget,
                                                   ClusterCursorManager::CursorLifetime::Mortal,
                                                   boost::none));
    }
    // Kill each cursor and verify that it was successfully killed.
    for (size_t i = 0; i < numCursors; ++i) {
        ASSERT_OK(getManager()->killCursor(getOperationContext(), cursorIds[i]));
        ASSERT(isMockCursorKilled(i));
    }
}

// Test that killing an unknown cursor returns an error with code ErrorCodes::CursorNotFound.
TEST_F(ClusterCursorManagerTest, KillCursorUnknown) {
    Status killResult = getManager()->killCursor(getOperationContext(), 5);
    ASSERT_EQ(ErrorCodes::CursorNotFound, killResult);
}

// Test that killing an unknown cursor returns an error with code ErrorCodes::CursorNotFound,
// even if there is an existing cursor with the same namespace but a different cursor id.
TEST_F(ClusterCursorManagerTest, KillCursorWrongCursorId) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    Status killResult = getManager()->killCursor(getOperationContext(), cursorId + 1);
    ASSERT_EQ(ErrorCodes::CursorNotFound, killResult);
}

// Test that killing all mortal expired cursors correctly kills a mortal expired cursor.
TEST_F(ClusterCursorManagerTest, KillMortalCursorsInactiveSinceBasic) {
    ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                           allocateMockCursor(),
                                           nss,
                                           ClusterCursorManager::CursorType::SingleTarget,
                                           ClusterCursorManager::CursorLifetime::Mortal,
                                           boost::none));
    getManager()->killMortalCursorsInactiveSince(getOperationContext(), getClockSource()->now());
    ASSERT(isMockCursorKilled(0));
}

// Test that killing all mortal expired cursors does not kill a cursor that is unexpired.
TEST_F(ClusterCursorManagerTest, KillMortalCursorsInactiveSinceSkipUnexpired) {
    Date_t timeBeforeCursorCreation = getClockSource()->now();
    getClockSource()->advance(Milliseconds(1));
    ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                           allocateMockCursor(),
                                           nss,
                                           ClusterCursorManager::CursorType::SingleTarget,
                                           ClusterCursorManager::CursorLifetime::Mortal,
                                           boost::none));
    getManager()->killMortalCursorsInactiveSince(getOperationContext(), timeBeforeCursorCreation);
    ASSERT(!isMockCursorKilled(0));
}

// Test that killing all mortal expired cursors does not kill a cursor that is immortal.
TEST_F(ClusterCursorManagerTest, KillMortalCursorsInactiveSinceSkipImmortal) {
    ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                           allocateMockCursor(),
                                           nss,
                                           ClusterCursorManager::CursorType::SingleTarget,
                                           ClusterCursorManager::CursorLifetime::Immortal,
                                           boost::none));
    getManager()->killMortalCursorsInactiveSince(getOperationContext(), getClockSource()->now());
    ASSERT(!isMockCursorKilled(0));
}

// Test that killing all mortal expired cursors does not kill a mortal expired cursor that is
// pinned.
TEST_F(ClusterCursorManagerTest, ShouldNotKillPinnedCursors) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pin = assertGet(
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker));
    getManager()->killMortalCursorsInactiveSince(getOperationContext(), getClockSource()->now());
    ASSERT(!isMockCursorKilled(0));
    pin.returnCursor(ClusterCursorManager::CursorState::NotExhausted);
    getManager()->killMortalCursorsInactiveSince(getOperationContext(), getClockSource()->now());
    ASSERT(isMockCursorKilled(0));
}

// Test that killing all mortal expired cursors kills the correct cursors when multiple cursors are
// registered.
TEST_F(ClusterCursorManagerTest, KillMortalCursorsInactiveSinceMultipleCursors) {
    const size_t numCursors = 10;
    const size_t numKilledCursorsExpected = 3;
    Date_t cutoff;
    for (size_t i = 0; i < numCursors; ++i) {
        if (i < numKilledCursorsExpected) {
            cutoff = getClockSource()->now();
        }
        ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
        getClockSource()->advance(Milliseconds(1));
    }
    getManager()->killMortalCursorsInactiveSince(getOperationContext(), cutoff);
    for (size_t i = 0; i < numCursors; ++i) {
        if (i < numKilledCursorsExpected) {
            ASSERT(isMockCursorKilled(i));
        } else {
            ASSERT(!isMockCursorKilled(i));
        }
    }
}

// Test that killMortalCursorsInactiveSince() increases cursorsTimeOut().
TEST_F(ClusterCursorManagerTest, KillMortalCursorsInactiveSinceCursorsTimedOut) {
    ASSERT_EQ(0ULL, getManager()->cursorsTimedOut());
    ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                           allocateMockCursor(),
                                           nss,
                                           ClusterCursorManager::CursorType::SingleTarget,
                                           ClusterCursorManager::CursorLifetime::Mortal,
                                           boost::none));
    ASSERT_EQ(1ULL,
              getManager()->killMortalCursorsInactiveSince(getOperationContext(),
                                                           getClockSource()->now()));
    ASSERT_EQ(1ULL, getManager()->cursorsTimedOut());
}

// Test that killing all cursors successfully kills all cursors.
TEST_F(ClusterCursorManagerTest, KillAllCursors) {
    const size_t numCursors = 10;
    for (size_t i = 0; i < numCursors; ++i) {
        ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    }
    getManager()->killAllCursors(getOperationContext());
    for (size_t i = 0; i < numCursors; ++i) {
        ASSERT(isMockCursorKilled(i));
    }
}

TEST_F(ClusterCursorManagerTest, KillCursorsSatisfyingAlwaysTrueKillsAllCursors) {
    const size_t numCursors = 10;
    for (size_t i = 0; i < numCursors; ++i) {
        ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    }
    auto pred = [](CursorId, const ClusterCursorManager::CursorEntry&) {
        return true;
    };
    auto nKilled = getManager()->killCursorsSatisfying(getOperationContext(), std::move(pred));
    ASSERT_EQ(nKilled, numCursors);
    for (size_t i = 0; i < numCursors; ++i) {
        ASSERT(isMockCursorKilled(i));
    }
}

TEST_F(ClusterCursorManagerTest, KillCursorsSatisfyingAlwaysFalseKillsNoCursors) {
    const size_t numCursors = 10;
    for (size_t i = 0; i < numCursors; ++i) {
        ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    }
    auto pred = [](CursorId, const ClusterCursorManager::CursorEntry&) {
        return false;
    };
    auto nKilled = getManager()->killCursorsSatisfying(getOperationContext(), std::move(pred));
    ASSERT_EQ(nKilled, 0);
    for (size_t i = 0; i < numCursors; ++i) {
        ASSERT(!isMockCursorKilled(i));
    }
}

TEST_F(ClusterCursorManagerTest, KillCursorsSatisfyingOnlyKillsMatchingSubset) {
    const size_t numCursors = 10;
    stdx::unordered_set<CursorId> idsToKill;
    auto shouldKillCursor = [](size_t idx) {
        return idx % 2 == 0;
    };
    for (size_t i = 0; i < numCursors; ++i) {
        auto swCursorId =
            getManager()->registerCursor(getOperationContext(),
                                         allocateMockCursor(),
                                         nss,
                                         ClusterCursorManager::CursorType::SingleTarget,
                                         ClusterCursorManager::CursorLifetime::Mortal,
                                         boost::none);
        ASSERT_OK(swCursorId);
        if (shouldKillCursor(i))
            idsToKill.insert(swCursorId.getValue());
    }
    auto pred = [&](CursorId id, const ClusterCursorManager::CursorEntry&) {
        return idsToKill.contains(id);
    };
    auto nKilled = getManager()->killCursorsSatisfying(getOperationContext(), std::move(pred));
    ASSERT_EQ(nKilled, numCursors / 2);
    for (size_t i = 0; i < numCursors; ++i) {
        if (shouldKillCursor(i))
            ASSERT(isMockCursorKilled(i));
        else
            ASSERT(!isMockCursorKilled(i));
    }
}

// Tests that we can kill cusors based on their opkey.
TEST_F(ClusterCursorManagerTest, KillCursorsSatisfyingBasedOnOpKey) {
    const size_t numCursors = 10;
    for (size_t i = 0; i < numCursors; ++i) {
        ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    }
    auto pred = [&](CursorId id, const ClusterCursorManager::CursorEntry& entry) {
        return entry.getOperationKey() == getOperationContext()->getOperationKey();
    };
    auto nKilled = getManager()->killCursorsSatisfying(getOperationContext(), std::move(pred));
    ASSERT_EQ(nKilled, numCursors);
    for (size_t i = 0; i < numCursors; ++i) {
        ASSERT(isMockCursorKilled(i));
    }
}

// Tests that killCursors with a passing auth check succeeds.
TEST_F(ClusterCursorManagerTest, KillCursorsWithAuthCheckSuccessfulAuthCheckSucceeds) {
    const auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    // Kill the cursor and verify that it was successfully killed.
    ASSERT_OK(getManager()->killCursorWithAuthCheck(
        getOperationContext(), cursorId, successKillCursorAuthChecker));
    ASSERT(isMockCursorKilled(0));
}

// Tests that killCursors with a failing auth check fails.
TEST_F(ClusterCursorManagerTest, KillCursorsWithAuthCheckFailingAuthCheckFails) {
    const auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    // Kill the cursor and verify that it was successfully killed.
    ASSERT_EQ(getManager()->killCursorWithAuthCheck(
                  getOperationContext(), cursorId, failKillCursorAuthChecker),
              ErrorCodes::Unauthorized);
}

// Test that the Client that registered a cursor is correctly recorded.
TEST_F(ClusterCursorManagerTest, CorrectlyRecordsOriginatingClient) {
    ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                           allocateMockCursor(),
                                           nss,
                                           ClusterCursorManager::CursorType::MultiTarget,
                                           ClusterCursorManager::CursorLifetime::Mortal,
                                           boost::none));
    // Now insert some cursors under a different client.
    const size_t numAltClientCursors = 10;
    {
        auto otherClient = getServiceContext()->getService()->makeClient("otherClient");
        auto otherOpCtx = otherClient->makeOperationContext();
        AlternativeClientRegion acr(otherClient);
        for (size_t i = 0; i < numAltClientCursors; ++i) {
            ASSERT_OK(getManager()->registerCursor(otherOpCtx.get(),
                                                   allocateMockCursor(),
                                                   nss,
                                                   ClusterCursorManager::CursorType::MultiTarget,
                                                   ClusterCursorManager::CursorLifetime::Mortal,
                                                   boost::none));
        }
    }

    auto pred = [client = getClient()](CursorId id,
                                       const ClusterCursorManager::CursorEntry& entry) {
        return entry.originatingClientUuid() == client->getUUID();
    };
    // Ensure we only matched the initial client, not the alternate one.
    auto nKilled = getManager()->killCursorsSatisfying(getOperationContext(), std::move(pred));
    ASSERT_EQ(nKilled, 1);
    ASSERT(isMockCursorKilled(0));
    for (size_t i = 1; i < numAltClientCursors + 1; ++i) {
        ASSERT(!isMockCursorKilled(i));
    }
}

// Test that a new ClusterCursorManager's stats() is initially zero for the cursor counts.
TEST_F(ClusterCursorManagerTest, StatsInitAsZero) {
    auto stats = this->stats();
    ASSERT_EQ(0U, stats.multiTarget);
    ASSERT_EQ(0U, stats.singleTarget);
    ASSERT_EQ(0U, stats.pinned);
}

// Test that registering a sharded cursor updates the corresponding counter in stats().
TEST_F(ClusterCursorManagerTest, StatsRegisterShardedCursor) {
    ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                           allocateMockCursor(),
                                           nss,
                                           ClusterCursorManager::CursorType::MultiTarget,
                                           ClusterCursorManager::CursorLifetime::Mortal,
                                           boost::none));
    ASSERT_EQ(1U, stats().multiTarget);
}

// Test that registering a not-sharded cursor updates the corresponding counter in stats().
TEST_F(ClusterCursorManagerTest, StatsRegisterNotShardedCursor) {
    ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                           allocateMockCursor(),
                                           nss,
                                           ClusterCursorManager::CursorType::SingleTarget,
                                           ClusterCursorManager::CursorLifetime::Mortal,
                                           boost::none));
    ASSERT_EQ(1U, stats().singleTarget);
}

// Test that checking out a cursor updates the pinned counter in stats().
TEST_F(ClusterCursorManagerTest, StatsPinCursor) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::MultiTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);

    ASSERT_EQ(1U, stats().pinned);
}

// Test that registering multiple sharded and not-sharded cursors updates the corresponding
// counters in stats().
TEST_F(ClusterCursorManagerTest, StatsRegisterMultipleCursors) {
    const size_t numShardedCursors = 10;
    for (size_t i = 0; i < numShardedCursors; ++i) {
        ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::MultiTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));

        auto stats = this->stats();
        ASSERT_EQ(i + 1, stats.multiTarget);
        ASSERT_EQ(0U, stats.singleTarget);
    }
    const size_t numNotShardedCursors = 10;
    for (size_t i = 0; i < numNotShardedCursors; ++i) {
        ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));

        auto stats = this->stats();
        ASSERT_EQ(numShardedCursors, stats.multiTarget);
        ASSERT_EQ(i + 1, stats.singleTarget);
    }
}

// Test that killing a sharded cursor decrements the corresponding counter in stats().
TEST_F(ClusterCursorManagerTest, StatsKillShardedCursor) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::MultiTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));

    ASSERT_EQ(1U, stats().multiTarget);
    ASSERT_OK(getManager()->killCursor(getOperationContext(), cursorId));

    ASSERT_EQ(0U, stats().multiTarget);
}

// Test that killing a not-sharded cursor decrements the corresponding counter in stats().
TEST_F(ClusterCursorManagerTest, StatsKillNotShardedCursor) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));

    ASSERT_EQ(1U, stats().singleTarget);
    ASSERT_OK(getManager()->killCursor(getOperationContext(), cursorId));

    ASSERT_EQ(0U, stats().singleTarget);
}

// Test that killing a pinned cursor decrements the corresponding counter in stats().
TEST_F(ClusterCursorManagerTest, StatsKillPinnedCursor) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::MultiTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);

    ASSERT_EQ(1U, stats().pinned);

    killCursorFromDifferentOpCtx(cursorId);

    ASSERT_EQ(getOperationContext()->checkForInterruptNoAssert(), ErrorCodes::CursorKilled);
    ASSERT_EQ(0U, stats().pinned);
}

// Test that exhausting a sharded cursor decrements the corresponding counter in stats().
TEST_F(ClusterCursorManagerTest, StatsExhaustShardedCursor) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::MultiTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(pinnedCursor.getStatus());
    ASSERT_OK(pinnedCursor.getValue()->next().getStatus());

    ASSERT_EQ(1U, stats().multiTarget);
    pinnedCursor.getValue().returnCursor(ClusterCursorManager::CursorState::Exhausted);

    ASSERT_EQ(0U, stats().multiTarget);
}

// Test that exhausting a not-sharded cursor decrements the corresponding counter in stats().
TEST_F(ClusterCursorManagerTest, StatsExhaustNotShardedCursor) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(pinnedCursor.getStatus());
    ASSERT_OK(pinnedCursor.getValue()->next().getStatus());

    ASSERT_EQ(1U, stats().singleTarget);
    pinnedCursor.getValue().returnCursor(ClusterCursorManager::CursorState::Exhausted);

    ASSERT_EQ(0U, stats().singleTarget);
}

// Test that checking a pinned cursor in as exhausted decrements the corresponding counter in
// stats().
TEST_F(ClusterCursorManagerTest, StatsExhaustPinnedCursor) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(pinnedCursor.getStatus());
    ASSERT_OK(pinnedCursor.getValue()->next().getStatus());

    ASSERT_EQ(1U, stats().pinned);
    pinnedCursor.getValue().returnCursor(ClusterCursorManager::CursorState::Exhausted);

    ASSERT_EQ(0U, stats().pinned);
}

// Test that checking a pinned cursor in as *not* exhausted decrements the corresponding counter in
// stats().
TEST_F(ClusterCursorManagerTest, StatsCheckInWithoutExhaustingPinnedCursor) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(pinnedCursor.getStatus());
    ASSERT_OK(pinnedCursor.getValue()->next().getStatus());

    ASSERT_EQ(1U, stats().pinned);
    pinnedCursor.getValue().returnCursor(ClusterCursorManager::CursorState::NotExhausted);

    ASSERT_EQ(0U, stats().pinned);
}

// Test that the PinnedCursor default constructor creates a pin that owns no cursor.
TEST_F(ClusterCursorManagerTest, PinnedCursorDefaultConstructor) {
    ClusterCursorManager::PinnedCursor pinnedCursor;
    ASSERT_EQ(0, pinnedCursor.getCursorId());
}

// Test that returning a pinned cursor correctly unpins the cursor, and leaves the pin owning no
// cursor.
TEST_F(ClusterCursorManagerTest, PinnedCursorReturnCursorNotExhausted) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto registeredCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(registeredCursor.getStatus());
    ASSERT_EQ(cursorId, registeredCursor.getValue().getCursorId());
    ASSERT_NE(0, cursorId);
    registeredCursor.getValue().returnCursor(ClusterCursorManager::CursorState::NotExhausted);
    ASSERT_EQ(0, registeredCursor.getValue().getCursorId());
    auto checkedOutCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(checkedOutCursor.getStatus());
}

// Test that returning a pinned cursor with 'Exhausted' correctly de-registers and destroys the
// cursor, and leaves the pin owning no cursor.
TEST_F(ClusterCursorManagerTest, PinnedCursorReturnCursorExhausted) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto registeredCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(registeredCursor.getStatus());
    ASSERT_EQ(cursorId, registeredCursor.getValue().getCursorId());
    ASSERT_NE(0, cursorId);
    ASSERT_OK(registeredCursor.getValue()->next().getStatus());
    registeredCursor.getValue().returnCursor(ClusterCursorManager::CursorState::Exhausted);
    ASSERT_EQ(0, registeredCursor.getValue().getCursorId());

    // Cursor should have been killed and destroyed.
    ASSERT_NOT_OK(getManager()
                      ->checkOutCursor(cursorId, getOperationContext(), successAuthChecker)
                      .getStatus());
    ASSERT(isMockCursorKilled(0));
}

// Test that when a cursor is returned as exhausted but is still managing non-exhausted remote
// cursors, the cursor is destroyed immediately.
TEST_F(ClusterCursorManagerTest, PinnedCursorReturnCursorExhaustedWithNonExhaustedRemotes) {
    auto mockCursor = allocateMockCursor();

    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               std::move(mockCursor),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto registeredCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(registeredCursor.getStatus());
    ASSERT_EQ(cursorId, registeredCursor.getValue().getCursorId());
    ASSERT_NE(0, cursorId);
    ASSERT_OK(registeredCursor.getValue()->next().getStatus());
    registeredCursor.getValue().returnCursor(ClusterCursorManager::CursorState::Exhausted);
    ASSERT_EQ(0, registeredCursor.getValue().getCursorId());

    // Cursor should be killed as soon as it's checked in.
    ASSERT(isMockCursorKilled(0));
    ASSERT_NOT_OK(getManager()
                      ->checkOutCursor(cursorId, getOperationContext(), successAuthChecker)
                      .getStatus());
}

// Test that the PinnedCursor move assignment operator correctly kills the cursor if it has not yet
// been returned.
TEST_F(ClusterCursorManagerTest, PinnedCursorMoveAssignmentKill) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    pinnedCursor = ClusterCursorManager::PinnedCursor();
    ASSERT(isMockCursorKilled(0));
}

// Test that the PinnedCursor destructor correctly kills the cursor if it has not yet been returned.
TEST_F(ClusterCursorManagerTest, PinnedCursorDestructorKill) {
    {
        auto cursorId =
            assertGet(getManager()->registerCursor(getOperationContext(),
                                                   allocateMockCursor(),
                                                   nss,
                                                   ClusterCursorManager::CursorType::SingleTarget,
                                                   ClusterCursorManager::CursorLifetime::Mortal,
                                                   boost::none));
        auto pinnedCursor =
            getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    }
    ASSERT(isMockCursorKilled(0));
}

// Test that PinnedCursor::remotesExhausted() correctly forwards to the underlying mock cursor.
TEST_F(ClusterCursorManagerTest, RemotesExhausted) {
    auto mockCursor = allocateMockCursor();
    ASSERT_FALSE(mockCursor->remotesExhausted());

    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               std::move(mockCursor),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(pinnedCursor.getStatus());
    ASSERT_FALSE(pinnedCursor.getValue()->remotesExhausted());
}

// Test that killed cursors which are still pinned are not destroyed immediately.
TEST_F(ClusterCursorManagerTest, DoNotDestroyKilledPinnedCursors) {
    const Date_t cutoff = getClockSource()->now();
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(pinnedCursor.getStatus());

    killCursorFromDifferentOpCtx(cursorId);

    ASSERT_EQ(getOperationContext()->checkForInterruptNoAssert(), ErrorCodes::CursorKilled);
    ASSERT(!isMockCursorKilled(0));

    // The cursor cleanup system should not destroy the cursor either.
    getManager()->killMortalCursorsInactiveSince(getOperationContext(), cutoff);

    // The cursor's operation context should be marked as interrupted, but the cursor itself should
    // not have been destroyed.
    ASSERT(!isMockCursorKilled(0));

    // The cursor can be destroyed once it is returned to the manager.
    pinnedCursor.getValue().returnCursor(ClusterCursorManager::CursorState::NotExhausted);
    ASSERT(isMockCursorKilled(0));
}

// Test that a cursor correctly stores API parameters.
TEST_F(ClusterCursorManagerTest, CursorStoresAPIParameters) {
    APIParameters apiParams = APIParameters();
    apiParams.setAPIVersion("2");
    apiParams.setAPIStrict(true);
    apiParams.setAPIDeprecationErrors(true);

    auto cursor = allocateMockCursor();
    cursor->setAPIParameters(apiParams);

    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               std::move(cursor),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor = assertGet(
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker));

    auto storedAPIParams = pinnedCursor->getAPIParameters();
    ASSERT_EQ("2", *storedAPIParams.getAPIVersion());
    ASSERT_TRUE(*storedAPIParams.getAPIStrict());
    ASSERT_TRUE(*storedAPIParams.getAPIDeprecationErrors());
}

TEST_F(ClusterCursorManagerTest, CannotRegisterCursorDuringShutdown) {
    ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                           allocateMockCursor(),
                                           nss,
                                           ClusterCursorManager::CursorType::SingleTarget,
                                           ClusterCursorManager::CursorLifetime::Mortal,
                                           boost::none));
    ASSERT(!isMockCursorKilled(0));

    getManager()->shutdown(getOperationContext());

    ASSERT(isMockCursorKilled(0));

    ASSERT_EQUALS(ErrorCodes::ShutdownInProgress,
                  getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
}

TEST_F(ClusterCursorManagerTest, PinnedCursorNotKilledOnShutdown) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));

    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    getManager()->shutdown(getOperationContext());

    ASSERT_EQ(getOperationContext()->checkForInterruptNoAssert(), ErrorCodes::CursorKilled);
    ASSERT(!isMockCursorKilled(0));

    // Even if it's checked back in as not exhausted, it should have been marked as killed when
    // shutdown() was called.
    pinnedCursor.getValue().returnCursor(ClusterCursorManager::CursorState::NotExhausted);
    ASSERT(isMockCursorKilled(0));
}

TEST_F(ClusterCursorManagerTest, CannotCheckoutCursorDuringShutdown) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    ASSERT(!isMockCursorKilled(0));

    getManager()->shutdown(getOperationContext());

    ASSERT(isMockCursorKilled(0));

    ASSERT_EQUALS(ErrorCodes::ShutdownInProgress,
                  getManager()
                      ->checkOutCursor(cursorId, getOperationContext(), successAuthChecker)
                      .getStatus());
}

/**
 * Test that a manager whose cursors do not have sessions does not return them.
 */
TEST_F(ClusterCursorManagerTest, CursorsWithoutSessions) {
    // Add a cursor with no session to the cursor manager.
    ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                           allocateMockCursor(),
                                           nss,
                                           ClusterCursorManager::CursorType::SingleTarget,
                                           ClusterCursorManager::CursorLifetime::Mortal,
                                           boost::none));

    // Manager should have no active sessions.
    LogicalSessionIdSet lsids;
    getManager()->appendActiveSessions(&lsids);
    ASSERT_EQ(lsids.size(), size_t(0));
}

/**
 * Test a manager that has one cursor running inside of a session.
 */
TEST_F(ClusterCursorManagerTest, OneCursorWithASession) {
    // Add a cursor with a session to the cursor manager.
    auto lsid = makeLogicalSessionIdForTest();
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(lsid),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));

    // Retrieve all sessions active in manager - set should contain just lsid.
    LogicalSessionIdSet lsids;
    getManager()->appendActiveSessions(&lsids);
    ASSERT_EQ(lsids.size(), size_t(1));
    ASSERT(lsids.find(lsid) != lsids.end());

    // Retrieve all cursors for this lsid - should be just ours.
    auto cursors = getManager()->getCursorsForSession(lsid);
    ASSERT_EQ(cursors.size(), size_t(1));
    ASSERT(cursors.find(cursorId) != cursors.end());

    // Remove the cursor from the manager.
    ASSERT_OK(getManager()->killCursor(getOperationContext(), cursorId));

    // There should be no more cursor entries by session id.
    LogicalSessionIdSet sessions;
    getManager()->appendActiveSessions(&sessions);
    ASSERT(sessions.empty());
    ASSERT(getManager()->getCursorsForSession(lsid).empty());
}

/**
 * Test getting the lsid of a cursor while it is checked out of the manager.
 */
TEST_F(ClusterCursorManagerTest, GetSessionIdsWhileCheckedOut) {
    // Add a cursor with a session to the cursor manager.
    auto lsid = makeLogicalSessionIdForTest();
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(lsid),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));

    // Check the cursor out, then try to append cursors, see that we get one.
    auto res = getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT(res.isOK());

    auto cursors = getManager()->getCursorsForSession(lsid);
    ASSERT_EQ(cursors.size(), size_t(1));
}

/**
 * Test a manager with multiple cursors running inside of the same session.
 */
TEST_F(ClusterCursorManagerTest, MultipleCursorsWithSameSession) {
    // Add two cursors on the same session to the cursor manager.
    auto lsid = makeLogicalSessionIdForTest();
    auto cursorId1 =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(lsid),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto cursorId2 =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(lsid),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));

    // Retrieve all sessions - set should contain just lsid.
    stdx::unordered_set<LogicalSessionId, LogicalSessionIdHash> lsids;
    getManager()->appendActiveSessions(&lsids);
    ASSERT_EQ(lsids.size(), size_t(1));
    ASSERT(lsids.find(lsid) != lsids.end());

    // Retrieve all cursors for session - should be both cursors.
    auto cursors = getManager()->getCursorsForSession(lsid);
    ASSERT_EQ(cursors.size(), size_t(2));
    ASSERT(cursors.find(cursorId1) != cursors.end());
    ASSERT(cursors.find(cursorId2) != cursors.end());

    // Remove one cursor from the manager.
    ASSERT_OK(getManager()->killCursor(getOperationContext(), cursorId1));

    // Should still be able to retrieve the session.
    lsids.clear();
    getManager()->appendActiveSessions(&lsids);
    ASSERT_EQ(lsids.size(), size_t(1));
    ASSERT(lsids.find(lsid) != lsids.end());

    // Should still be able to retrieve remaining cursor by session.
    cursors = getManager()->getCursorsForSession(lsid);
    ASSERT_EQ(cursors.size(), size_t(1));
    ASSERT(cursors.find(cursorId2) != cursors.end());
}

/**
 * Test a manager with multiple cursors running inside of different sessions.
 */
TEST_F(ClusterCursorManagerTest, MultipleCursorsMultipleSessions) {
    auto lsid1 = makeLogicalSessionIdForTest();
    auto lsid2 = makeLogicalSessionIdForTest();

    // Register two cursors with different lsids, and one without.
    CursorId cursor1 =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(lsid1),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));

    CursorId cursor2 =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(lsid2),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));

    ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                           allocateMockCursor(),
                                           nss,
                                           ClusterCursorManager::CursorType::SingleTarget,
                                           ClusterCursorManager::CursorLifetime::Mortal,
                                           boost::none));

    // Retrieve all sessions - should be both lsids.
    LogicalSessionIdSet lsids;
    getManager()->appendActiveSessions(&lsids);
    ASSERT_EQ(lsids.size(), size_t(2));
    ASSERT(lsids.find(lsid1) != lsids.end());
    ASSERT(lsids.find(lsid2) != lsids.end());

    // Retrieve cursors for each session - should be just one.
    auto cursors1 = getManager()->getCursorsForSession(lsid1);
    ASSERT_EQ(cursors1.size(), size_t(1));
    ASSERT(cursors1.find(cursor1) != cursors1.end());

    auto cursors2 = getManager()->getCursorsForSession(lsid2);
    ASSERT_EQ(cursors2.size(), size_t(1));
    ASSERT(cursors2.find(cursor2) != cursors2.end());
}

/**
 * Test a manager with many cursors running inside of different sessions.
 */
TEST_F(ClusterCursorManagerTest, ManyCursorsManySessions) {
    const int count = 10000;
    for (int i = 0; i < count; i++) {
        auto lsid = makeLogicalSessionIdForTest();
        ASSERT_OK(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(lsid),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    }

    // Retrieve all sessions.
    LogicalSessionIdSet lsids;
    getManager()->appendActiveSessions(&lsids);
    ASSERT_EQ(lsids.size(), size_t(count));
}

TEST_F(ClusterCursorManagerTest, CheckAuthForKillCursors) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));

    ASSERT_EQ(ErrorCodes::CursorNotFound,
              getManager()->checkAuthCursor(
                  getOperationContext(), cursorId + 1, successKillCursorAuthChecker));
    ASSERT_EQ(
        ErrorCodes::Unauthorized,
        getManager()->checkAuthCursor(getOperationContext(), cursorId, failKillCursorAuthChecker));
    ASSERT_OK(getManager()->checkAuthCursor(
        getOperationContext(), cursorId, successKillCursorAuthChecker));
}

// Regression test for SERVER-128198: the auth checker for killCursors must receive the cursor's
// *stored* namespace, not the client-supplied request namespace.
TEST_F(ClusterCursorManagerTest, KillCursorsAuthCheckerReceivesStoredNamespace) {
    const NamespaceString cursorNss =
        NamespaceString::createNamespaceString_forTest("testdb.testcoll");
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               cursorNss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));

    NamespaceString receivedNss;
    KillCursorAuthzCheckFn captureNss =
        [&receivedNss](KillCursorAuthzCheckFnInputType input) -> Status {
        receivedNss = input.nss;
        return Status::OK();
    };
    ASSERT_OK(getManager()->killCursorWithAuthCheck(getOperationContext(), cursorId, captureNss));
    ASSERT_EQ(receivedNss, cursorNss);
}

TEST_F(ClusterCursorManagerTest, CheckAuthForReleaseMemory) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));

    ASSERT_EQ(ErrorCodes::CursorNotFound,
              getManager()->checkAuthCursor(
                  getOperationContext(), cursorId + 1, successReleaseMemoryAuthChecker));
    ASSERT_EQ(ErrorCodes::Unauthorized,
              getManager()->checkAuthCursor(
                  getOperationContext(), cursorId, failReleaseMemoryAuthChecker));
    ASSERT_OK(getManager()->checkAuthCursor(
        getOperationContext(), cursorId, successReleaseMemoryAuthChecker));
}

TEST_F(ClusterCursorManagerTest, PinnedCursorReturnsUnderlyingCursorTxnNumber) {
    const TxnNumber txnNumber = 5;
    auto cursorId = assertGet(
        getManager()->registerCursor(getOperationContext(),
                                     allocateMockCursor(makeLogicalSessionIdForTest(), txnNumber),
                                     nss,
                                     ClusterCursorManager::CursorType::SingleTarget,
                                     ClusterCursorManager::CursorLifetime::Mortal,
                                     boost::none));

    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(pinnedCursor.getStatus());

    // The underlying cursor's txnNumber should be returned.
    ASSERT(pinnedCursor.getValue()->getTxnNumber());
    ASSERT_EQ(txnNumber, *pinnedCursor.getValue()->getTxnNumber());
}

TEST_F(ClusterCursorManagerTest, ChangeStreamCursorMetricsTrackPinned) {

    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;

    if (!capturer.canReadMetrics()) {
        return;
    }

    // total_pinned starts at zero.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenPinned), 0);

    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(boost::none, boost::none, true),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(pinnedCursor.getStatus());
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenPinned), 1);

    // Returning a cursor should decrement the pinned cursors counter.
    pinnedCursor.getValue().returnCursor(ClusterCursorManager::CursorState::NotExhausted);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenPinned), 0);
}

// An in-place rebuild tears the old cursor down without 'checkInCursor()', so it must still lower
// the pinned change stream cursor gauge or the gauge leaks a count on each rebuild.
TEST_F(ClusterCursorManagerTest, RebuildDoesNotLeakPinnedChangeStreamCursorGauge) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;

    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenPinned), 0);

    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(boost::none, boost::none, true),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinned = assertGet(
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker));
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenPinned), 1);

    // The rebuild tears the old cursor down and leaves a placeholder; the gauge must drop.
    pinned.detachCursorKeepingEntry();
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenPinned), 0);

    // The rebuild re-registers under the same id and re-checks out the replacement.
    setForcedCursorId(getOperationContext(), cursorId);
    auto replacementId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(boost::none, boost::none, true),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    ASSERT_EQ(cursorId, replacementId);

    auto pinnedReplacement = assertGet(
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker));
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenPinned), 1);

    // Returning the replacement balances the gauge back to zero.
    pinnedReplacement.returnCursor(ClusterCursorManager::CursorState::NotExhausted);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenPinned), 0);
}

// A transparent rebuild kills the old cursor in place and re-registers a replacement under the same
// id. The operation's memory tracker is deliberately left attached across the rebuild: the
// replacement is a continuation of the same logical stream, so it keeps the stream's memory
// high-water mark, just as the lifetime metrics are moved onto it. Detaching the tracker here would
// make the reported peak drop across a rebuild.
TEST_F(ClusterCursorManagerTest, RebuildKeepsOperationMemoryTracker) {
    OperationContext* opCtx = getOperationContext();

    // Charge the operation tracker the way the initial aggregate's stages would, then hand it to
    // the cursor the way 'registerCursor()' does.
    auto* opTracker = OperationMemoryUsageTracker::getOperationMemoryUsageTracker(opCtx);
    opTracker->add(1000);
    ASSERT_EQ(1000, opTracker->peakTrackedMemoryBytes());

    auto cursorId =
        assertGet(getManager()->registerCursor(opCtx,
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    ASSERT_FALSE(OperationMemoryUsageTracker::hasTrackerOnOpCtx(opCtx));

    // Checking the cursor out parks the operation tracker back on the opCtx for the getMore.
    auto pinned = assertGet(getManager()->checkOutCursor(cursorId, opCtx, successAuthChecker));
    ASSERT_TRUE(OperationMemoryUsageTracker::hasTrackerOnOpCtx(opCtx));
    ASSERT_EQ(1000, OperationMemoryUsageTracker::getIfExists(opCtx)->peakTrackedMemoryBytes());

    // The rebuild tears the old cursor down but leaves the operation tracker in place.
    pinned.detachCursorKeepingEntry();
    ASSERT_TRUE(OperationMemoryUsageTracker::hasTrackerOnOpCtx(opCtx));

    // The replacement registered under the same id adopts the same tracker, peak and all.
    setForcedCursorId(opCtx, cursorId);
    auto replacementId =
        assertGet(getManager()->registerCursor(opCtx,
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    ASSERT_EQ(cursorId, replacementId);

    auto replacement = assertGet(getManager()->checkOutCursor(cursorId, opCtx, successAuthChecker));
    ASSERT_EQ(1000, OperationMemoryUsageTracker::getIfExists(opCtx)->peakTrackedMemoryBytes());
}

TEST_F(ClusterCursorManagerTest, CursorToGenericCursorIncludesChangeStreamMetrics) {
    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(boost::none, boost::none, true),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));

    auto pinnedCursor =
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker);
    ASSERT_OK(pinnedCursor.getStatus());

    ChangeStreamCursorMetrics csMetrics;
    csMetrics.setOptime(Timestamp(42, 7));
    pinnedCursor.getValue()->updateMetrics(csMetrics);

    auto gc = pinnedCursor.getValue().toGenericCursor();
    ASSERT(gc.getChangeStreams().has_value());
    ASSERT(gc.getChangeStreams()->getOptime().has_value());
    ASSERT_EQ(Timestamp(42, 7), *gc.getChangeStreams()->getOptime());
}

// The enclosing getMore of an in-place rebuild collects its query stats through the PinnedCursor
// overload of 'collectQueryStatsMongos'. 'rebuildInGetMore' suppresses the nested rebuild's
// collection (the ClusterClientCursorGuard overload), not the enclosing getMore's.
TEST_F(ClusterCursorManagerTest,
       CollectQueryStatsMongosPinnedCursorIsNotSuppressedByRebuildInGetMore) {
    CurOp::get(getOperationContext())->debug().getAdditiveMetrics().nBatches = 7;

    auto cursorId =
        assertGet(getManager()->registerCursor(getOperationContext(),
                                               allocateMockCursor(),
                                               nss,
                                               ClusterCursorManager::CursorType::SingleTarget,
                                               ClusterCursorManager::CursorLifetime::Mortal,
                                               boost::none));
    auto pinned = assertGet(
        getManager()->checkOutCursor(cursorId, getOperationContext(), successAuthChecker));

    change_stream::kEndOfTransactionRebuildState(getOperationContext()).rebuildInGetMore = true;
    collectQueryStatsMongos(getOperationContext(), pinned);

    // The getMore's additive metrics were folded into the cursor, so the collection was not
    // suppressed.
    ASSERT_EQ(7, pinned->getNBatches());
}


}  // namespace

}  // namespace mongo
