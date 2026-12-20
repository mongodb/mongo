// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/transport/session_manager_common.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/admission/egress_response_rate_limiter.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/platform/atomic.h"
#include "mongo/transport/mock_session.h"
#include "mongo/transport/session.h"
#include "mongo/transport/session_manager_common_mock.h"
#include "mongo/transport/session_workflow_p.h"
#include "mongo/transport/transport_layer_mock.h"
#include "mongo/unittest/join_thread.h"
#include "mongo/unittest/thread_assertion_monitor.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/cancellation.h"
#include "mongo/util/clock_source_mock.h"
#include "mongo/util/concurrency/notification.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/net/connection_purpose.h"
#include "mongo/util/time_support.h"

#include <cerrno>
#include <memory>
#include <mutex>
#include <vector>

#include <sys/resource.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo::transport {
namespace {

class SessionManagerCommonTest : public ServiceContextTest {
public:
    auto makeClient(std::shared_ptr<Session> session) {
        return getServiceContext()->getService()->makeClient("test", std::move(session));
    }
};

TEST_F(SessionManagerCommonTest, VerifyMaxOpenSessionsBasedOnRlimit) {
    struct rlimit originalLimit, newLimit;
    auto rlimitReturnCode = getrlimit(RLIMIT_NOFILE, &originalLimit);
    const auto savedErrno1 = errno;
    ASSERT_EQ(rlimitReturnCode, 0) << savedErrno1;

    ASSERT_GTE(originalLimit.rlim_max, 10);

    newLimit = originalLimit;
    newLimit.rlim_cur = 10;
    rlimitReturnCode = setrlimit(RLIMIT_NOFILE, &newLimit);
    const auto savedErrno2 = errno;
    ASSERT_EQ(rlimitReturnCode, 0) << savedErrno2;

    // 80% of half of 10 is 4, which is the arithmetic we want to verify in the
    // `getSupportedMax` function via the `maxOpenSessions` getter.
    MockSessionManagerCommon sm(getServiceContext());
    ASSERT_EQ(sm.maxOpenSessions(), 4);

    rlimitReturnCode = setrlimit(RLIMIT_NOFILE, &originalLimit);
    const auto savedErrno3 = errno;
    ASSERT_EQ(rlimitReturnCode, 0) << savedErrno3;
}

// The three tests below verify that onClientConnect/onClientDisconnect correctly
// updates the number of sessions on the load balancer port and the priority port.

TEST_F(SessionManagerCommonTest, OnClientConnectAndDisconnectLoadBalancedSessions) {
    TransportLayerMock tl;
    MockSessionManagerCommon sm(getServiceContext());
    ASSERT_EQ(sm.getSessionStats().numLoadBalancedSessions, 0);

    FailPointEnableBlock fp("clientIsLoadBalancedPeer");
    auto session = MockSession::create(&tl);
    auto client = makeClient(session);
    sm.onClientConnect(client.get());
    ASSERT_EQ(sm.getSessionStats().numLoadBalancedSessions, 1);
    ASSERT_EQ(sm.getSessionStats().numPrioritySessions, 0);

    sm.onClientDisconnect(client.get());
    ASSERT_EQ(sm.getSessionStats().numLoadBalancedSessions, 0);
    ASSERT_EQ(sm.getSessionStats().numPrioritySessions, 0);
}

TEST_F(SessionManagerCommonTest, OnClientConnectAndDisconnectPrioritySessions) {
    TransportLayerMock tl;
    MockSessionManagerCommon sm(getServiceContext());
    ASSERT_EQ(sm.getSessionStats().numPrioritySessions, 0);

    auto session = std::make_shared<MockPrioritySession>(&tl);
    auto client = makeClient(session);
    sm.onClientConnect(client.get());
    ASSERT_EQ(sm.getSessionStats().numLoadBalancedSessions, 0);
    ASSERT_EQ(sm.getSessionStats().numPrioritySessions, 1);

    sm.onClientDisconnect(client.get());
    ASSERT_EQ(sm.getSessionStats().numLoadBalancedSessions, 0);
    ASSERT_EQ(sm.getSessionStats().numPrioritySessions, 0);
}

TEST_F(SessionManagerCommonTest, OnClientConnectAndDisconnectStandardSessions) {
    TransportLayerMock tl;
    MockSessionManagerCommon sm(getServiceContext());

    auto session = MockSession::create(&tl);
    auto client = makeClient(session);
    sm.onClientConnect(client.get());
    ASSERT_EQ(sm.getSessionStats().numLoadBalancedSessions, 0);
    ASSERT_EQ(sm.getSessionStats().numPrioritySessions, 0);

    sm.onClientDisconnect(client.get());
    ASSERT_EQ(sm.getSessionStats().numLoadBalancedSessions, 0);
    ASSERT_EQ(sm.getSessionStats().numPrioritySessions, 0);
}

TEST_F(SessionManagerCommonTest, OnClientConnectAndDisconnectPrivilegedSessions) {
    TransportLayerMock tl;
    MockSessionManagerCommon sm(getServiceContext());
    ASSERT_EQ(sm.getSessionStats().numPrivilegedSessions, 0);

    // A priority-port session is privileged.
    auto session = std::make_shared<MockPrioritySession>(&tl);
    auto client = makeClient(session);
    sm.onClientConnect(client.get());
    ASSERT_EQ(sm.getSessionStats().numPrivilegedSessions, 1);

    sm.onClientDisconnect(client.get());
    ASSERT_EQ(sm.getSessionStats().numPrivilegedSessions, 0);
}

TEST_F(SessionManagerCommonTest, OnClientConnectAndDisconnectNonPrivilegedSessions) {
    TransportLayerMock tl;
    MockSessionManagerCommon sm(getServiceContext());

    auto session = MockSession::create(&tl);
    auto client = makeClient(session);
    sm.onClientConnect(client.get());
    ASSERT_EQ(sm.getSessionStats().numPrivilegedSessions, 0);

    sm.onClientDisconnect(client.get());
    ASSERT_EQ(sm.getSessionStats().numPrivilegedSessions, 0);
}

TEST_F(SessionManagerCommonTest, ShouldIncludeInConnectionsServerStatusDefaultsToFalse) {
    MockSessionManagerCommon sm(getServiceContext());
    ASSERT_FALSE(sm.shouldIncludeInConnectionsServerStatus());
}

TEST_F(SessionManagerCommonTest, GetSessionStatsMaxOpenSessions) {
    MockSessionManagerCommon sm(getServiceContext());
    ASSERT_EQ(sm.getSessionStats().maxOpenSessions, static_cast<int64_t>(sm.maxOpenSessions()));
}

TEST_F(SessionManagerCommonTest, GetSessionStatsNumRejectedSessions) {
    TransportLayerMock tl;
    MockSessionManagerCommon sm(getServiceContext());

    FailPointEnableBlock fp("rejectNewNonPriorityConnections");
    sm.startSession(MockSession::create(&tl));
    ASSERT_EQ(sm.getSessionStats().numRejectedSessions, 1);
}

TEST_F(SessionManagerCommonTest, RefuseIfAtSessionLimitBelowLimit) {
    TransportLayerMock tl;
    MockSessionManagerCommon sm(getServiceContext());

    ASSERT_FALSE(sm.refuseIfAtSessionLimit(*MockSession::create(&tl), 0));
    ASSERT_EQ(sm.getSessionStats().numRejectedSessions, 0);
}

TEST_F(SessionManagerCommonTest, RefuseIfAtSessionLimitCountsRefusal) {
    TransportLayerMock tl;
    MockSessionManagerCommon sm(getServiceContext());

    FailPointEnableBlock fp("rejectNewNonPriorityConnections");
    ASSERT_TRUE(sm.refuseIfAtSessionLimit(*MockSession::create(&tl), 0));
    ASSERT_EQ(sm.getSessionStats().numRejectedSessions, 1);
    ASSERT_EQ(sm.numOpenSessions(), 0);
}

TEST_F(SessionManagerCommonTest, RefuseIfAtSessionLimitExemptsPrivilegedSessions) {
    TransportLayerMock tl;
    MockSessionManagerCommon sm(getServiceContext());

    FailPointEnableBlock fp("rejectNewNonPriorityConnections");
    ASSERT_FALSE(sm.refuseIfAtSessionLimit(*std::make_shared<MockPrioritySession>(&tl), 0));
    ASSERT_EQ(sm.getSessionStats().numRejectedSessions, 0);
}

/** Lowers the limit on open sessions for the managers that a test constructs. */
class SessionLimitTest : public SessionManagerCommonTest {
public:
    void setUp() override {
        SessionManagerCommonTest::setUp();
        _savedMaxConns = std::exchange(serverGlobalParams.maxConns, 2);
    }

    void tearDown() override {
        serverGlobalParams.maxConns = _savedMaxConns;
        SessionManagerCommonTest::tearDown();
    }

private:
    size_t _savedMaxConns{};
};

TEST_F(SessionLimitTest, RefuseIfAtSessionLimitCountsAdmittedSessions) {
    TransportLayerMock tl;
    MockSessionManagerCommon sm(getServiceContext());
    ASSERT_EQ(sm.maxOpenSessions(), 2);

    ASSERT_FALSE(sm.refuseIfAtSessionLimit(*MockSession::create(&tl), 1));
    ASSERT_EQ(sm.getSessionStats().numRejectedSessions, 0);
    ASSERT_TRUE(sm.refuseIfAtSessionLimit(*MockSession::create(&tl), 2));
    ASSERT_EQ(sm.getSessionStats().numRejectedSessions, 1);
}

TEST_F(SessionLimitTest, RefuseIfAtSessionLimitExemptsPrivilegedSessionsPastLimit) {
    TransportLayerMock tl;
    MockSessionManagerCommon sm(getServiceContext());

    ASSERT_FALSE(sm.refuseIfAtSessionLimit(*std::make_shared<MockPrioritySession>(&tl), 2));
    ASSERT_EQ(sm.getSessionStats().numRejectedSessions, 0);
}

TEST_F(SessionManagerCommonTest, DisconnectShutdownAwareInterruptibleWakesOnShutdown) {
    unittest::threadAssertionMonitoredTest([&](auto& monitor) {
        MockSessionManagerCommon sm(getServiceContext());
        TransportLayerMock tl;
        // MockSession reports connected by default, so the tarpit waiter stays parked on the
        // shutdown token rather than bailing on a peer disconnect.
        auto session = std::make_shared<MockSession>(&tl);
        DisconnectShutdownAwareInterruptible interruptible{
            sm.getShutdownToken(), session.get(), getServiceContext()->getPreciseClockSource()};

        // Configure a small refresh rate with a single-token burst.
        // - The first throttle() below consumes the burst and admits immediately.
        // - The second (spawned) call then queues and parks on the Interruptible.
        // The tiny refresh rate gives a ~1000s wait window so the waiter stays parked until
        // shutdown rather than self-waking on a token.
        constexpr double kRefreshRatePerSec = 0.001;
        constexpr double kBurstCapacitySecs =
            1000.0;  // burst = refreshRate * burstCapacitySecs = 1.0
        auto& limiter = admission::EgressResponseRateLimiter::get(getServiceContext());
        limiter.updateRateParameters(kRefreshRatePerSec, kBurstCapacitySecs);
        const auto baselineAddedToQueue = limiter.stats().addedToQueue();

        // Consume the single burst token so the next throttle() cannot admit immediately.
        ASSERT_OK(limiter.throttle(&interruptible, getServiceContext()->getPreciseClockSource()));

        Notification<void> woke;
        std::vector<unittest::JoinThread> threads;
        threads.emplace_back(monitor.spawn([&]() {
            auto status =
                limiter.throttle(&interruptible, getServiceContext()->getPreciseClockSource());
            ASSERT_EQ(status.code(), ErrorCodes::InterruptedAtShutdown)
                << "egress throttle() should be interrupted by SessionManager shutdown, not return "
                   "OK or another error";
            woke.set();
        }));

        // Wait until the spawned thread has enqueued and is actually parked in the wait, then
        // cancel via shutdown().
        const auto parkDeadline = Date_t::now() + Seconds(30);
        while (limiter.stats().addedToQueue() == baselineAddedToQueue ||
               !interruptible.isWaitingForConditionOrInterrupt()) {
            if (Date_t::now() >= parkDeadline) {
                break;
            }
            sleepmillis(1);
        }
        ASSERT_GT(limiter.stats().addedToQueue(), baselineAddedToQueue)
            << "throttle() never enqueued a waiter";
        ASSERT(interruptible.isWaitingForConditionOrInterrupt());

        sm.shutdown(Seconds(30));
        woke.get();
    });
}

/** Tests with a MockSession that runs onClientConnect. */
class ReplicationPeerIdTest : public ClockSourceMockServiceContextTest {
public:
    struct Peer {
        std::shared_ptr<Session> session;
        ServiceContext::UniqueClient client;
    };

    void setUp() override {
        ClockSourceMockServiceContextTest::setUp();
        _sm.emplace(getServiceContext());
    }

    auto makeClient(std::shared_ptr<Session> session) {
        return getServiceContext()->getService()->makeClient("test", std::move(session));
    }

    Peer connect() {
        auto session = MockSession::create(&_tl);
        auto client = makeClient(session);
        sessionManager().onClientConnect(client.get());
        return {std::move(session), std::move(client)};
    }

    boost::optional<int64_t> peerId(const Peer& p) {
        return getReplicationId(p.session.get());
    }

    void advanceClock(Milliseconds d) {
        auto mock = checked_cast<ClockSourceMock*>(getServiceContext()->getFastClockSource());
        mock->advance(d);
    }

    std::vector<Peer> fillAllSlots() {
        std::vector<Peer> peers;
        for (size_t i = 0; i < repl::ReplSetConfig::kMaxMembers; i++) {
            peers.push_back(connect());
            sessionManager().markReplicationSession(peers.back().client.get());
        }
        return peers;
    }

    MockSessionManagerCommon& sessionManager() {
        invariant(_sm);
        return *_sm;
    }

private:
    TransportLayerMock _tl;
    boost::optional<MockSessionManagerCommon> _sm;
};

TEST_F(ReplicationPeerIdTest, UnmarkedSessionHasDefaultPurpose) {
    auto [session, client] = connect();
    EXPECT_EQ(getConnectionPurpose(session.get()), ConnectionPurpose::kDefault);
    EXPECT_EQ(getReplicationId(session.get()), boost::none);
}

TEST_F(ReplicationPeerIdTest, MarkedSessionHasCorrectPurposeAndId) {
    auto [session, client] = connect();
    sessionManager().markReplicationSession(client.get());
    EXPECT_EQ(getConnectionPurpose(session.get()), ConnectionPurpose::kReplication);
    EXPECT_NE(getReplicationId(session.get()), boost::none);
}

TEST_F(ReplicationPeerIdTest, ConnectAndDisconnectSlots) {
    auto a = connect();
    auto b = connect();
    sessionManager().markReplicationSession(a.client.get());
    sessionManager().markReplicationSession(b.client.get());
    EXPECT_NE(peerId(a), boost::none);
    EXPECT_NE(peerId(b), boost::none);
    EXPECT_NE(peerId(a), peerId(b));

    sessionManager().onClientDisconnect(a.client.get());

    auto c = connect();
    sessionManager().markReplicationSession(c.client.get());
    EXPECT_NE(peerId(c), boost::none);
}

TEST_F(ReplicationPeerIdTest, OverflowUnmarksSession) {
    std::vector<Peer> peers = fillAllSlots();

    auto overflow = connect();
    sessionManager().markReplicationSession(overflow.client.get());

    EXPECT_EQ(getConnectionPurpose(overflow.session.get()), ConnectionPurpose::kDefault);
    EXPECT_EQ(peerId(overflow), boost::none);

    // make sure existing slots are not affected
    for (const auto& peer : peers) {
        EXPECT_NE(peerId(peer), boost::none);
    }
}

TEST_F(ReplicationPeerIdTest, OverflowDisconnectNoop) {
    std::vector<Peer> peers = fillAllSlots();

    auto overflow = connect();
    sessionManager().markReplicationSession(overflow.client.get());

    // Should be a no-op
    sessionManager().onClientDisconnect(overflow.client.get());

    auto next = connect();
    sessionManager().markReplicationSession(next.client.get());
    EXPECT_EQ(peerId(next), boost::none);
}

TEST_F(ReplicationPeerIdTest, OverflowRetryAssignment) {
    std::vector<Peer> peers = fillAllSlots();

    auto overflow = connect();
    sessionManager().markReplicationSession(overflow.client.get());
    EXPECT_EQ(getConnectionPurpose(overflow.session.get()), ConnectionPurpose::kDefault);

    sessionManager().onClientDisconnect(peers[0].client.get());

    sessionManager().markReplicationSession(overflow.client.get());
    EXPECT_EQ(getConnectionPurpose(overflow.session.get()), ConnectionPurpose::kReplication);
    EXPECT_NE(peerId(overflow), boost::none);
}

TEST_F(ReplicationPeerIdTest, GaugeTimeAssignment) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }

    auto a = connect();
    auto aConnectTime = getServiceContext()->getFastClockSource()->now();
    sessionManager().markReplicationSession(a.client.get());
    EXPECT_NE(peerId(a), boost::none);
    EXPECT_EQ(
        capturer.readInt64Gauge(otel::metrics::MetricNames::kReplicationPrimaryPeerEstablishedTime,
                                std::make_tuple(static_cast<int64_t>(0))),
        aConnectTime.toMillisSinceEpoch());

    sessionManager().onClientDisconnect(a.client.get());
    advanceClock(Seconds(1));
    auto b = connect();
    auto bConnectTime = aConnectTime + Seconds(1);
    sessionManager().markReplicationSession(b.client.get());
    EXPECT_NE(peerId(b), boost::none);
    EXPECT_EQ(
        capturer.readInt64Gauge(otel::metrics::MetricNames::kReplicationPrimaryPeerEstablishedTime,
                                std::make_tuple(static_cast<int64_t>(0))),
        bConnectTime.toMillisSinceEpoch());
}

// A MockSession whose peer-disconnect state is settable from the test, simulating a client closing
// the socket mid-tarpit. The blocking waitForPeerDisconnectUntil() models a real poll(2) for
// POLLRDHUP: it parks on a condition variable that is woken immediately when the test flips the
// peer to disconnected.
class DisconnectableMockSession : public MockSession {
public:
    explicit DisconnectableMockSession(TransportLayer* tl) : MockSession(tl) {}

    void setConnected(bool v) {
        {
            std::lock_guard<std::mutex> lk(_mutex);
            _connected = v;
        }
        if (!v) {
            _cv.notify_all();
        }
    }

    bool waitForPeerDisconnectUntil(Date_t deadline) override {
        std::unique_lock<std::mutex> lk(_mutex);
        if (!_connected) {
            return true;
        }
        _cv.wait_until(lk, deadline.toSystemTimePoint(), [this] { return !_connected; });
        return !_connected;
    }

private:
    std::mutex _mutex;
    stdx::condition_variable _cv;
    bool _connected{true};
};

TEST_F(SessionManagerCommonTest, DisconnectShutdownAwareInterruptibleWakesOnClientDisconnect) {
    unittest::threadAssertionMonitoredTest([&](auto& monitor) {
        MockSessionManagerCommon sm(getServiceContext());
        TransportLayerMock tl;
        auto session = std::make_shared<DisconnectableMockSession>(&tl);
        DisconnectShutdownAwareInterruptible interruptible{
            sm.getShutdownToken(), session.get(), getServiceContext()->getPreciseClockSource()};

        // Same single-token-burst setup as the shutdown test: the first throttle() consumes the
        // burst, the second parks in the tarpit wait.
        constexpr double kRefreshRatePerSec = 0.001;
        constexpr double kBurstCapacitySecs = 1000.0;  // burst = 1.0
        auto& limiter = admission::EgressResponseRateLimiter::get(getServiceContext());
        limiter.updateRateParameters(kRefreshRatePerSec, kBurstCapacitySecs);
        const auto baselineAddedToQueue = limiter.stats().addedToQueue();

        ASSERT_OK(limiter.throttle(&interruptible, getServiceContext()->getPreciseClockSource()));

        Notification<void> woke;
        std::vector<unittest::JoinThread> threads;
        threads.emplace_back(monitor.spawn([&]() {
            auto status =
                limiter.throttle(&interruptible, getServiceContext()->getPreciseClockSource());
            ASSERT_EQ(status.code(), ErrorCodes::ClientDisconnect)
                << "egress throttle() should be interrupted by client disconnect, not return OK or "
                   "another error";
            woke.set();
        }));

        // Wait until the spawned thread has enqueued and is parked in the tarpit wait, then flip
        // the peer to disconnected. The mock's waitForPeerDisconnectUntil is woken by the CV
        // notification, mirroring a real poll(2) waking on POLLRDHUP.
        const auto parkDeadline = Date_t::now() + Seconds(30);
        while (limiter.stats().addedToQueue() == baselineAddedToQueue ||
               !interruptible.isWaitingForConditionOrInterrupt()) {
            if (Date_t::now() >= parkDeadline) {
                break;
            }
            sleepmillis(1);
        }
        ASSERT_GT(limiter.stats().addedToQueue(), baselineAddedToQueue)
            << "throttle() never enqueued a waiter";
        ASSERT(interruptible.isWaitingForConditionOrInterrupt());

        session->setConnected(false);
        woke.get();
    });
}

class UnpollableMockSession : public MockSession {
public:
    explicit UnpollableMockSession(TransportLayer* tl) : MockSession(tl) {}

    void setConnected(bool v) {
        _connected.store(v);
    }

    bool isConnected() override {
        return _connected.load();
    }

private:
    Atomic<bool> _connected{true};
};

// Session's default waitForPeerDisconnectUntil() has no socket to poll, but it must still block
// until the deadline. Returning early would turn DisconnectShutdownAwareInterruptible's retry loop
// into a spin for the full tarpit duration on every transport that does not override it.
TEST_F(SessionManagerCommonTest, DefaultWaitForPeerDisconnectUntilBlocksUntilDeadline) {
    TransportLayerMock tl;
    auto session = std::make_shared<UnpollableMockSession>(&tl);

    constexpr Milliseconds kWait{200};
    const auto start = Date_t::now();
    ASSERT_FALSE(session->waitForPeerDisconnectUntil(start + kWait));
    ASSERT_GTE(Date_t::now() - start, kWait);
}

// The default implementation samples isConnected(), so it still reports a disconnect that occurs
// while it is parked, well before the deadline.
TEST_F(SessionManagerCommonTest, DefaultWaitForPeerDisconnectUntilObservesDisconnect) {
    unittest::threadAssertionMonitoredTest([&](auto& monitor) {
        TransportLayerMock tl;
        auto session = std::make_shared<UnpollableMockSession>(&tl);
        const auto deadline = Date_t::now() + Seconds{30};

        std::vector<unittest::JoinThread> threads;
        threads.emplace_back(monitor.spawn([&]() {
            sleepmillis(100);
            session->setConnected(false);
        }));

        ASSERT_TRUE(session->waitForPeerDisconnectUntil(deadline));
        ASSERT_LT(Date_t::now(), deadline);
    });
}

// An already-disconnected session is reported without waiting for the deadline.
TEST_F(SessionManagerCommonTest, DefaultWaitForPeerDisconnectUntilReturnsAtOnceIfDisconnected) {
    TransportLayerMock tl;
    auto session = std::make_shared<UnpollableMockSession>(&tl);
    session->setConnected(false);

    const auto start = Date_t::now();
    ASSERT_TRUE(session->waitForPeerDisconnectUntil(start + Seconds{30}));
    ASSERT_LT(Date_t::now() - start, Seconds{30});
}

// Trips the shutdown token from inside the disconnect wait, reproducing the interleaving that
// SessionManager shutdown actually produces: it ends every session before draining, so the socket
// teardown surfaces as a peer disconnect and both causes are live when the loop re-checks.
class ShutdownRacingMockSession : public MockSession {
public:
    ShutdownRacingMockSession(TransportLayer* tl, CancellationSource* shutdownSource)
        : MockSession(tl), _shutdownSource(shutdownSource) {}

    bool waitForPeerDisconnectUntil(Date_t) override {
        _shutdownSource->cancel();
        return true;
    }

private:
    CancellationSource* const _shutdownSource;
};

// When shutdown and disconnect are both live, shutdown must be the reported cause. Otherwise a
// shutdown-induced release is indistinguishable from a client hangup, which would misattribute
// every graceful-drain wakeup on the transports whose end() wakes the wait.
TEST_F(SessionManagerCommonTest, ShutdownOutranksDisconnectWhenSessionTeardownWakesTheWait) {
    TransportLayerMock tl;
    CancellationSource shutdownSource;
    auto session = std::make_shared<ShutdownRacingMockSession>(&tl, &shutdownSource);
    DisconnectShutdownAwareInterruptible interruptible{
        shutdownSource.token(), session.get(), getServiceContext()->getPreciseClockSource()};

    ASSERT_THROWS_CODE(interruptible.sleepUntil(Date_t::now() + Seconds{30}),
                       DBException,
                       ErrorCodes::InterruptedAtShutdown);
}

}  // namespace
}  // namespace mongo::transport
