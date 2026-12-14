// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/session/logical_session_cache.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/auth/authorization_manager.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/server_parameter.h"
#include "mongo/db/service_context.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/service_liaison_mock.h"
#include "mongo/db/session/logical_session_cache_gen.h"
#include "mongo/db/session/logical_session_cache_impl.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/session/logical_session_id_helpers.h"
#include "mongo/db/session/sessions_collection.h"
#include "mongo/db/session/sessions_collection_mock.h"
#include "mongo/unittest/ensure_fcv.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/concurrency/thread_name.h"
#include "mongo/util/duration.h"
#include "mongo/util/time_support.h"

#include <list>
#include <memory>
#include <ostream>
#include <string>
#include <utility>

#include <absl/container/node_hash_map.h>
#include <absl/meta/type_traits.h>
#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>
// IWYU pragma: no_include "ext/alloc_traits.h"

namespace mongo {
namespace {

const Milliseconds kSessionTimeout =
    duration_cast<Milliseconds>(Minutes(kLocalLogicalSessionTimeoutMinutesDefault));
const Milliseconds kForceRefresh{kLogicalSessionRefreshMillisDefault};

using SessionList = std::list<LogicalSessionId>;

/**
 * Test fixture that sets up a session cache attached to a mock service liaison
 * and mock sessions collection implementation.
 */
class LogicalSessionCacheTest : public ServiceContextTest {
public:
    void setUp() override {
        ServiceContextTest::setUp();

        _service = std::make_shared<MockServiceLiaisonImpl>();
        _sessions = std::make_shared<MockSessionsCollectionImpl>();

        // Re-initialize the client after setting the AuthorizationManager to get an
        // AuthorizationSession.
        Client::releaseCurrent();
        Client::initThread(getThreadName(), getGlobalServiceContext()->getService());
        _opCtx = makeOperationContext();

        auto mockService = std::make_unique<MockServiceLiaison>(_service);
        auto mockSessions = std::make_unique<MockSessionsCollection>(_sessions);
        _cache = std::make_unique<LogicalSessionCacheImpl>(
            std::move(mockService),
            std::move(mockSessions),
            [](OperationContext*, SessionsCollection&, Date_t) {
                return 0; /* No op*/
            });
    }

    void waitUntilRefreshScheduled() {
        while (service()->jobs() < 2) {
            sleepmillis(10);
        }
    }

    std::unique_ptr<LogicalSessionCache>& cache() {
        return _cache;
    }

    std::shared_ptr<MockServiceLiaisonImpl> service() {
        return _service;
    }

    std::shared_ptr<MockSessionsCollectionImpl> sessions() {
        return _sessions;
    }

    OperationContext* opCtx() {
        return _opCtx.get();
    }

private:
    ServiceContext::UniqueOperationContext _opCtx;

    std::shared_ptr<MockServiceLiaisonImpl> _service;
    std::shared_ptr<MockSessionsCollectionImpl> _sessions;

    std::unique_ptr<LogicalSessionCache> _cache;
};

TEST_F(LogicalSessionCacheTest, ParentAndChildSessionsHaveEqualLogicalSessionRecord) {
    auto parentLsid = makeLogicalSessionIdForTest();
    auto lastUse = Date_t::now();
    auto parentSessionRecord = makeLogicalSessionRecord(parentLsid, lastUse);

    auto childSessionRecord0 = makeLogicalSessionRecord(
        makeLogicalSessionIdWithTxnNumberAndUUIDForTest(parentLsid), lastUse);
    ASSERT_BSONOBJ_EQ(parentSessionRecord.toBSON(), childSessionRecord0.toBSON());

    auto childSessionRecord1 =
        makeLogicalSessionRecord(makeLogicalSessionIdWithTxnUUIDForTest(parentLsid), lastUse);
    ASSERT_BSONOBJ_EQ(parentSessionRecord.toBSON(), childSessionRecord1.toBSON());
}

// Test that promoting from the cache updates the lastUse date of records
TEST_F(LogicalSessionCacheTest, VivifyUpdatesLastUse) {
    auto runTest = [&](const LogicalSessionId& lsid) {
        auto start = service()->now();

        // Insert the record into the sessions collection with 'start'
        ASSERT_OK(cache()->startSession(opCtx(), makeLogicalSessionRecord(lsid, start)));

        // Fast forward time and promote
        service()->fastForward(Milliseconds(500));
        ASSERT_OK(cache()->vivify(opCtx(), lsid));

        // Now that we promoted, lifetime of session should be extended
        service()->fastForward(kSessionTimeout - Milliseconds(500));
        ASSERT_OK(cache()->vivify(opCtx(), lsid));

        // We promoted again, so lifetime extended again
        service()->fastForward(kSessionTimeout - Milliseconds(500));
        ASSERT_OK(cache()->vivify(opCtx(), lsid));

        // Fast forward and promote
        service()->fastForward(kSessionTimeout - Milliseconds(10));
        ASSERT_OK(cache()->vivify(opCtx(), lsid));

        // Lifetime extended again
        service()->fastForward(Milliseconds(11));
        ASSERT_OK(cache()->vivify(opCtx(), lsid));
    };

    runTest(makeLogicalSessionIdForTest());
    runTest(makeLogicalSessionIdWithTxnNumberAndUUIDForTest());
    runTest(makeLogicalSessionIdWithTxnUUIDForTest());
}

TEST_F(LogicalSessionCacheTest, VivifyUpdatesLastUseOfParentSession) {
    auto runTest = [&](const LogicalSessionId& parentLsid, const LogicalSessionId& childLsid) {
        ASSERT_OK(
            cache()->startSession(opCtx(), makeLogicalSessionRecord(parentLsid, service()->now())));
        service()->fastForward(Minutes(1));
        ASSERT_OK(cache()->vivify(opCtx(), childLsid));
        ASSERT_OK(cache()->refreshNow(opCtx()));

        auto records = sessions()->sessions();
        ASSERT_EQ(1, records.size());
        ASSERT_EQ(service()->now(), records.begin()->second.getLastUse());
        sessions()->clearSessions();
    };

    auto parentLsid = makeLogicalSessionIdForTest();
    runTest(parentLsid, makeLogicalSessionIdWithTxnNumberAndUUIDForTest(parentLsid));
    runTest(parentLsid, makeLogicalSessionIdWithTxnUUIDForTest(parentLsid));
    runTest(makeLogicalSessionIdWithTxnNumberAndUUIDForTest(parentLsid),
            makeLogicalSessionIdWithTxnUUIDForTest(parentLsid));
}

// Test the startSession method
TEST_F(LogicalSessionCacheTest, StartSession) {
    auto runTest = [&](const LogicalSessionId& lsid0, const LogicalSessionId& lsid1) {
        auto parentLsid0 = getParentSessionId(lsid0);
        auto record = makeLogicalSessionRecord(lsid0, service()->now());

        // Test starting a new session
        ASSERT_OK(cache()->startSession(opCtx(), record));

        // Record will not be in the collection yet; refresh must happen first.
        ASSERT(!sessions()->has(lsid0));

        // Do refresh, cached records should get flushed to collection.
        ASSERT(cache()->refreshNow(opCtx()).isOK());
        if (parentLsid0) {
            ASSERT(!sessions()->has(lsid0));
            ASSERT(sessions()->has(*parentLsid0));
        } else {
            ASSERT(sessions()->has(lsid0));
        }

        // Try to start the same session again, should succeed.
        ASSERT_OK(cache()->startSession(opCtx(), record));

        // Try to start a session that is already in the sessions collection but
        // is not in our local cache, should succeed.
        auto record1 = makeLogicalSessionRecord(lsid1, service()->now());
        sessions()->add(record1);
        ASSERT_OK(cache()->startSession(opCtx(), record1));

        // Try to start a session that has expired from our cache, and is no
        // longer in the sessions collection, should succeed
        service()->fastForward(Milliseconds(kSessionTimeout.count() + 5));
        sessions()->remove(parentLsid0 ? *parentLsid0 : lsid0);
        if (parentLsid0) {
            ASSERT(!sessions()->has(lsid0));
            ASSERT(!sessions()->has(*parentLsid0));
        } else {
            ASSERT(!sessions()->has(lsid0));
        }
        ASSERT_OK(cache()->startSession(opCtx(), record));
    };

    runTest(makeLogicalSessionIdForTest(), makeLogicalSessionIdForTest());
    runTest(makeLogicalSessionIdWithTxnNumberAndUUIDForTest(),
            makeLogicalSessionIdWithTxnNumberAndUUIDForTest());
    runTest(makeLogicalSessionIdWithTxnUUIDForTest(), makeLogicalSessionIdWithTxnUUIDForTest());
}

// Test the endSessions method.
TEST_F(LogicalSessionCacheTest, EndSessions) {
    const auto lsids = []() -> std::vector<LogicalSessionId> {
        auto lsid0 = makeLogicalSessionIdForTest();
        auto lsid1 = makeLogicalSessionIdForTest();
        auto lsid2 = makeLogicalSessionIdWithTxnNumberAndUUIDForTest(lsid1);
        auto lsid3 = makeLogicalSessionIdWithTxnUUIDForTest(lsid1);
        return {lsid0, lsid1, lsid2, lsid3};
    }();

    for (const auto& lsid : lsids) {
        ASSERT_OK(cache()->startSession(opCtx(), makeLogicalSessionRecord(lsid, service()->now())));
    }
    ASSERT_EQ(2UL, cache()->size());

    // Verify that it is invalid to pass an lsid with a parent lsid into endSessions.
    ASSERT_THROWS_CODE(cache()->endSessions({lsids[2]}), DBException, ErrorCodes::InvalidOptions);
    ASSERT_THROWS_CODE(cache()->endSessions({lsids[3]}), DBException, ErrorCodes::InvalidOptions);

    cache()->endSessions({lsids[0], lsids[1]});
}

// The set of sessions waiting to be ended is bounded by maxSessions, within one call.
TEST_F(LogicalSessionCacheTest, EndSessionsBoundedByMaxSessions) {
    unittest::ServerParameterGuard maxSessionsController{"maxSessions", 3};

    LogicalSessionIdSet removed;
    sessions()->setRemoveHook([&](const LogicalSessionIdSet& lsids) { removed = lsids; });

    LogicalSessionIdSet lsids;
    for (int i = 0; i < 5; ++i) {
        lsids.insert(makeLogicalSessionIdForTest());
    }
    cache()->endSessions(lsids);

    ASSERT_OK(cache()->refreshNow(opCtx()));
    ASSERT_EQ(3UL, removed.size());
    ASSERT_EQ(3, cache()->getStats().getLastSessionsCollectionJobEntriesEnded());
}

// Ending sessions past the bound, across calls, drops the extra sessions instead of throwing.
TEST_F(LogicalSessionCacheTest, EndSessionsBeyondMaxSessionsDoesNotThrow) {
    unittest::ServerParameterGuard maxSessionsController{"maxSessions", 3};

    LogicalSessionIdSet removed;
    sessions()->setRemoveHook([&](const LogicalSessionIdSet& lsids) { removed = lsids; });

    const auto lsid0 = makeLogicalSessionIdForTest();
    const auto lsid1 = makeLogicalSessionIdForTest();
    cache()->endSessions({lsid0, lsid1});
    ASSERT_DOES_NOT_THROW(
        cache()->endSessions({makeLogicalSessionIdForTest(), makeLogicalSessionIdForTest()}));

    // Ending a session that is already waiting to be ended is still a no-op once the bound is hit.
    ASSERT_DOES_NOT_THROW(cache()->endSessions({lsid0}));

    ASSERT_OK(cache()->refreshNow(opCtx()));
    ASSERT_EQ(3UL, removed.size());
    ASSERT(removed.contains(lsid0));
    ASSERT(removed.contains(lsid1));
}

// Sessions restored after a failed refresh still respect the bound.
TEST_F(LogicalSessionCacheTest, EndSessionsBoundedAfterFailedRefresh) {
    unittest::ServerParameterGuard maxSessionsController{"maxSessions", 3};

    LogicalSessionIdSet firstBatch;
    for (int i = 0; i < 3; ++i) {
        firstBatch.insert(makeLogicalSessionIdForTest());
    }
    cache()->endSessions(firstBatch);

    // While the refresh is removing the first batch, more sessions are ended. When the removal
    // fails, the first batch is merged back with them.
    sessions()->setRemoveHook([&](const LogicalSessionIdSet&) {
        LogicalSessionIdSet secondBatch;
        for (int i = 0; i < 3; ++i) {
            secondBatch.insert(makeLogicalSessionIdForTest());
        }
        cache()->endSessions(secondBatch);
        uasserted(ErrorCodes::WriteConcernTimeout, "Simulated removal failure");
    });
    ASSERT_NOT_OK(cache()->refreshNow(opCtx()));

    LogicalSessionIdSet removed;
    sessions()->setRemoveHook([&](const LogicalSessionIdSet& lsids) { removed = lsids; });
    ASSERT_OK(cache()->refreshNow(opCtx()));
    ASSERT_EQ(3UL, removed.size());
}

// A negative maxSessions would disable both caps, so it is rejected.
TEST_F(LogicalSessionCacheTest, MaxSessionsRejectsNegativeValues) {
    unittest::ServerParameterGuard maxSessionsController{"maxSessions", 3};
    auto* param = ServerParameterSet::getNodeParameterSet()->get("maxSessions");

    ASSERT_NOT_OK(param->setFromString("-1"));
    ASSERT_EQ(3, maxSessions);
    ASSERT_OK(param->setFromString("0"));
    ASSERT_EQ(0, maxSessions);
}

// Test the peekCached method.
TEST_F(LogicalSessionCacheTest, PeekCached) {
    auto lsid0 = makeLogicalSessionIdForTest();
    auto record0 = makeLogicalSessionRecord(lsid0, service()->now());
    ASSERT_OK(cache()->startSession(opCtx(), record0));
    ASSERT_BSONOBJ_EQ(record0.toBSON(), cache()->peekCached(lsid0)->toBSON());

    // Verify that it is invalid to pass an lsid with a parent lsid into peekCached.
    auto lsid1 = makeLogicalSessionIdWithTxnNumberAndUUIDForTest(lsid0);
    ASSERT_THROWS_CODE(cache()->peekCached(lsid1), DBException, ErrorCodes::InvalidOptions);
    auto lsid2 = makeLogicalSessionIdWithTxnUUIDForTest(lsid0);
    ASSERT_THROWS_CODE(cache()->peekCached(lsid2), DBException, ErrorCodes::InvalidOptions);
}

// Test that session cache properly expires lsids after 30 minutes of no use
TEST_F(LogicalSessionCacheTest, BasicSessionExpiration) {
    // Insert a lsid
    auto record = makeLogicalSessionRecordForTest();
    ASSERT_OK(cache()->startSession(opCtx(), record));
    ASSERT_EQ(1UL, cache()->size());

    // Force it to expire
    service()->fastForward(Milliseconds(kSessionTimeout.count() + 5));

    // Check that it is no longer in the cache
    ASSERT_OK(cache()->refreshNow(opCtx()));
    ASSERT_EQ(0UL, cache()->size());
}

// Test large sets of cache-only session lsids
TEST_F(LogicalSessionCacheTest, ManySignedLsidsInCacheRefresh) {
    int count = 10000;
    for (int i = 0; i < count; i++) {
        auto record = makeLogicalSessionRecordForTest();
        ASSERT_OK(cache()->startSession(opCtx(), record));
    }

    // Check that all signedLsids refresh
    sessions()->setRefreshHook([&count](const LogicalSessionRecordSet& sessions) {
        ASSERT_EQ(sessions.size(), size_t(count));
        return SessionsCollection::RefreshSessionsResult{};
    });

    // Force a refresh
    service()->fastForward(kForceRefresh);
    ASSERT_OK(cache()->refreshNow(opCtx()));
}

//
TEST_F(LogicalSessionCacheTest, RefreshMatrixSessionState) {
    const std::vector<std::vector<std::string>> stateNames = {
        {"active", "inactive"},
        {"running", "not running"},
        {"expired", "unexpired"},
        {"ended", "not ended"},
        {"cursor", "no cursor"},
    };
    struct {
        // results that we test for after the _refresh
        bool inCollection;
        bool killed;
    } testCases[] = {
        // 0, active, running, expired, ended, cursor
        {false, true},
        // 1, inactive, running, expired, ended, cursor
        {false, true},
        // 2, active, not running, expired, ended, cursor
        {false, true},
        // 3, inactive, not running, expired, ended, cursor
        {false, true},
        // 4, active, running, unexpired, ended, cursor
        {false, true},
        // 5, inactive, running, unexpired, ended, cursor
        {false, true},
        // 6, active, not running, unexpired, ended, cursor
        {false, true},
        // 7, inactive, not running, unexpired, ended, cursor
        {false, true},
        // 8, active, running, expired, not ended, cursor
        {true, false},
        // 9, inactive, running, expired, not ended, cursor
        {false, true},
        // 10, active, not running, expired, not ended, cursor
        {true, false},
        // 11, inactive, not running, expired, not ended, cursor
        {false, true},
        // 12, active, running, unexpired, not ended, cursor
        {true, false},
        // 13, inactive, running, unexpired, not ended, cursor
        {true, false},
        // 14, active, not running, unexpired, not ended, cursor
        {true, false},
        // 15, inactive, not running, unexpired, not ended, cursor
        {true, false},
        // 16, active, running, expired, ended, no cursor
        {false, true},
        // 17, inactive, running, expired, ended, no cursor
        {false, true},
        // 18, active, not running, expired, ended, no cursor
        {false, true},
        // 19, inactive, not running, expired, ended, no cursor
        {false, true},
        // 20, active, running, unexpired, ended, no cursor
        {false, true},
        // 21, inactive, running, unexpired, ended, no cursor
        {false, true},
        // 22, active, not running, unexpired, ended, no cursor
        {false, true},
        // 23, inactive, not running, unexpired, ended, no cursor
        {false, true},
        // 24, active, running, expired, not ended, no cursor
        {true, false},
        // 25, inactive, running, expired, not ended, no cursor
        {false, true},
        // 26, active, not running, expired, not ended, no cursor
        {true, false},
        // 27, inactive, not running, expired, not ended, no cursor
        {false, false},
        // 28, active, running, unexpired, not ended, no cursor
        {true, false},
        // 29, inactive, running, unexpired, not ended, no cursor
        {true, false},
        // 30, active, not running, unexpired, not ended, no cursor
        {true, false},
        // 31, inactive, not running, unexpired, not ended, no cursor
        {true, false},
    };

    std::vector<LogicalSessionId> ids;
    for (int i = 0; i < 32; i++) {

        bool active = !(i & 1);
        bool running = !(i & 2);
        bool expired = !(i & 4);
        bool ended = !(i & 8);
        bool cursor = !(i & 16);

        auto lsid = makeLogicalSessionIdForTest();
        ids.push_back(lsid);
        auto lsRecord = makeLogicalSessionRecord(lsid, service()->now() + Milliseconds(500));

        if (running) {
            service()->add(lsid);
        }
        if (active) {
            ASSERT_OK(cache()->startSession(opCtx(), lsRecord));
        }
        if (!expired) {
            sessions()->add(lsRecord);
        }
        if (ended) {
            LogicalSessionIdSet lsidSet;
            lsidSet.emplace(lsid);
            cache()->endSessions(lsidSet);
        }
        if (cursor) {
            service()->addCursorSession(lsid);
        }
    }

    // Force a refresh
    service()->fastForward(kForceRefresh);
    ASSERT_OK(cache()->refreshNow(opCtx()));

    for (int i = 0; i < 32; i++) {
        std::stringstream failText;
        failText << "case " << i << " : ";
        for (int j = 0; j < 4; j++) {
            failText << stateNames[j][i >> j & 1] << " ";
        }
        failText << " session case failed: ";

        ASSERT(sessions()->has(ids[i]) == testCases[i].inCollection)
            << failText.str()
            << (testCases[i].inCollection ? "session wasn't in collection"
                                          : "session was in collection");
        ASSERT((service()->matchKilled(ids[i]) != nullptr) == testCases[i].killed)
            << failText.str()
            << (testCases[i].killed ? "session wasn't killed" : "session was killed");
    }
}

// Test that refresh operations use kExempt admission priority
TEST_F(LogicalSessionCacheTest, RefreshUsesKExemptAdmissionPriority) {
    AdmissionContext::Priority refreshPriority = AdmissionContext::Priority::kNormal;

    // Insert a session so there's something to refresh
    auto record = makeLogicalSessionRecordForTest();
    ASSERT_OK(cache()->startSession(opCtx(), record));

    // Set up a hook that runs during refresh to capture the admission priority
    sessions()->setRefreshHook([&refreshPriority](const LogicalSessionRecordSet&) {
        auto* currentOpCtx = Client::getCurrent()->getOperationContext();
        if (currentOpCtx) {
            refreshPriority = ExecutionAdmissionContext::get(currentOpCtx).getPriority();
        }
        return SessionsCollection::RefreshSessionsResult{};
    });

    // Force a refresh
    service()->fastForward(kForceRefresh);
    ASSERT_OK(cache()->refreshNow(opCtx()));
    ASSERT_EQ(refreshPriority, AdmissionContext::Priority::kExempt)
        << "LogicalSessionCacheRefresh should use kExempt admission priority";
}

namespace {
bool containsLsid(const LogicalSessionRecordSet& records, const LogicalSessionId& lsid) {
    for (const auto& record : records) {
        if (record.getId() == lsid) {
            return true;
        }
    }
    return false;
}

// Runs one refresh whose sessions all fail with `error`, then returns whether the failed session
// is retried by the next refresh.
bool failedSessionIsRetried(LogicalSessionCache* cache,
                            OperationContext* opCtx,
                            MockSessionsCollectionImpl* sessions,
                            Status error) {
    auto record = makeLogicalSessionRecordForTest();
    ASSERT_OK(cache->startSession(opCtx, record));

    sessions->setRefreshHook([&](const LogicalSessionRecordSet& toRefresh) {
        return SessionsCollection::RefreshSessionsResult{{toRefresh.begin(), toRefresh.end()},
                                                         {error}};
    });
    ASSERT_EQ(cache->refreshNow(opCtx), error);

    LogicalSessionRecordSet retried;
    sessions->setRefreshHook([&](const LogicalSessionRecordSet& toRefresh) {
        retried = toRefresh;
        return SessionsCollection::RefreshSessionsResult{};
    });
    ASSERT_OK(cache->refreshNow(opCtx));
    return containsLsid(retried, record.getId());
}
}  // namespace

// Sessions that fail to refresh because the job deadline fired must not be retried by the next
// refresh; re-storing the backlog would just cause the next cycle to hit the same wall.
TEST_F(LogicalSessionCacheTest, SessionFailedWithMaxTimeMSIsNotRetriedWhenJobTimeoutEnabled) {
    unittest::ServerParameterGuard timeoutController{"logicalSessionCacheJobTimeoutEnabled", true};
    ASSERT_FALSE(
        failedSessionIsRetried(cache().get(),
                               opCtx(),
                               sessions().get(),
                               Status(ErrorCodes::MaxTimeMSExpired, "refresh job deadline fired")));
}

// Sessions that fail to refresh for any other reason must still be retried by the next refresh.
TEST_F(LogicalSessionCacheTest, SessionFailedWithOtherErrorIsRetriedWhenJobTimeoutEnabled) {
    unittest::ServerParameterGuard timeoutController{"logicalSessionCacheJobTimeoutEnabled", true};
    ASSERT_TRUE(failedSessionIsRetried(cache().get(),
                                       opCtx(),
                                       sessions().get(),
                                       Status(ErrorCodes::WriteConcernTimeout, "wc timeout")));
}

// With the job timeout disabled, even MaxTimeMSExpired failures must be retried.
TEST_F(LogicalSessionCacheTest, SessionFailedWithMaxTimeMSIsRetriedWhenJobTimeoutDisabled) {
    unittest::ServerParameterGuard timeoutController{"logicalSessionCacheJobTimeoutEnabled", false};
    ASSERT_TRUE(failedSessionIsRetried(cache().get(),
                                       opCtx(),
                                       sessions().get(),
                                       Status(ErrorCodes::MaxTimeMSExpired, "caller's maxTimeMS")));
}

/**
 * Test fixture that allows verification of the reap callback.
 */
class LogicalSessionCacheReapTest : public ServiceContextTest {
public:
    void setUp() override {
        ServiceContextTest::setUp();

        _service = std::make_shared<MockServiceLiaisonImpl>();
        _sessions = std::make_shared<MockSessionsCollectionImpl>();

        Client::releaseCurrent();
        Client::initThread(getThreadName(), getGlobalServiceContext()->getService());
        _opCtx = makeOperationContext();

        auto mockService = std::make_unique<MockServiceLiaison>(_service);
        auto mockSessions = std::make_unique<MockSessionsCollection>(_sessions);

        // Create cache with a reap callback that captures the admission priority
        _cache = std::make_unique<LogicalSessionCacheImpl>(
            std::move(mockService),
            std::move(mockSessions),
            [this](OperationContext* opCtx, SessionsCollection&, Date_t) {
                _reapPriority = ExecutionAdmissionContext::get(opCtx).getPriority();
                return 0;
            });
    }

    std::unique_ptr<LogicalSessionCache>& cache() {
        return _cache;
    }

    std::shared_ptr<MockServiceLiaisonImpl> service() {
        return _service;
    }

    std::shared_ptr<MockSessionsCollectionImpl> sessions() {
        return _sessions;
    }

    OperationContext* opCtx() {
        return _opCtx.get();
    }

    AdmissionContext::Priority reapPriority() const {
        return _reapPriority;
    }

private:
    ServiceContext::UniqueOperationContext _opCtx;
    std::shared_ptr<MockServiceLiaisonImpl> _service;
    std::shared_ptr<MockSessionsCollectionImpl> _sessions;
    std::unique_ptr<LogicalSessionCache> _cache;
    AdmissionContext::Priority _reapPriority = AdmissionContext::Priority::kNormal;
};

// Test that reap operations use kExempt admission priority
TEST_F(LogicalSessionCacheReapTest, ReapUsesKExemptAdmissionPriority) {
    // Force a reap
    cache()->reapNow(opCtx());
    ASSERT_EQ(reapPriority(), AdmissionContext::Priority::kExempt)
        << "LogicalSessionCacheReap should use kExempt admission priority";
}

// ---------------------------------------------------------------------------
// withRefreshTimeout tests
// ---------------------------------------------------------------------------

TEST(WithRefreshTimeoutTest, AddsMaxTimeMSWhenTimeoutEnabled) {
    unittest::ServerParameterGuard timeoutController{"logicalSessionCacheJobTimeoutEnabled", true};
    unittest::ServerParameterGuard intervalController{
        "logicalSessionRefreshMillis",
        10000  // 10 seconds
    };

    BSONObj capturedBatch;
    auto captureFn = [&capturedBatch](BSONObj batch) -> Status {
        capturedBatch = batch.getOwned();
        return Status::OK();
    };

    auto wrapped = SessionsCollection::withRefreshTimeout(captureFn);
    auto status = wrapped(BSON("update" << "system.sessions"
                                        << "updates" << BSONArray()));
    ASSERT_OK(status);

    // maxTimeMS should be 90% of logicalSessionRefreshMillis = 10000 * 9 / 10 = 9000
    ASSERT_TRUE(capturedBatch.hasField("maxTimeMS"))
        << "expected maxTimeMS field in batch: " << capturedBatch;
    ASSERT_EQ(capturedBatch["maxTimeMS"].Long(), 9000LL);
}

TEST(WithRefreshTimeoutTest, DoesNotAddMaxTimeMSWhenTimeoutDisabled) {
    unittest::ServerParameterGuard timeoutController{"logicalSessionCacheJobTimeoutEnabled", false};

    BSONObj capturedBatch;
    auto captureFn = [&capturedBatch](BSONObj batch) -> Status {
        capturedBatch = batch.getOwned();
        return Status::OK();
    };

    auto wrapped = SessionsCollection::withRefreshTimeout(captureFn);
    auto status = wrapped(BSON("update" << "system.sessions"
                                        << "updates" << BSONArray()));
    ASSERT_OK(status);

    ASSERT_FALSE(capturedBatch.hasField("maxTimeMS"))
        << "expected no maxTimeMS field when flag is disabled: " << capturedBatch;
}

TEST(WithRefreshTimeoutTest, TimeoutIsNinetyPercentOfRefreshInterval) {
    unittest::ServerParameterGuard timeoutController{"logicalSessionCacheJobTimeoutEnabled", true};
    unittest::ServerParameterGuard intervalController{
        "logicalSessionRefreshMillis",
        300000  // 5 minutes (the default)
    };

    BSONObj capturedBatch;
    auto captureFn = [&capturedBatch](BSONObj batch) -> Status {
        capturedBatch = batch.getOwned();
        return Status::OK();
    };

    auto wrapped = SessionsCollection::withRefreshTimeout(captureFn);
    ASSERT_OK(wrapped(BSONObj()));

    // 300000 * 9 / 10 = 270000
    ASSERT_EQ(capturedBatch["maxTimeMS"].Long(), 270000LL);
}

}  // namespace
}  // namespace mongo
