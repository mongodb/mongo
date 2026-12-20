// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/transport/session_manager_common.h"

#include <boost/optional.hpp>

#ifndef _WIN32
#include <sys/resource.h>
#endif

#include "mongo/db/auth/restriction_environment.h"
#include "mongo/db/multitenancy_gen.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/logv2/log.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/platform/atomic.h"
#include "mongo/stdx/condition_variable.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/transport/ingress_handshake_metrics.h"
#include "mongo/transport/session.h"
#include "mongo/transport/session_manager_common_gen.h"
#include "mongo/transport/session_workflow.h"
#include "mongo/transport/transport_options_gen.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/net/connection_purpose.h"
#include "mongo/util/observable_mutex.h"
#include "mongo/util/observable_mutex_registry.h"
#include "mongo/util/processinfo.h"

#include <mutex>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kNetwork

namespace mongo::transport {
namespace {

MONGO_FAIL_POINT_DEFINE(rejectNewNonPriorityConnections);

thread_local decltype(ServerGlobalParams::maxIncomingConnsOverride)::Snapshot
    maxIncomingConnsOverride;

/** Some diagnostic data that we will want to log about a Client after its death. */
struct ClientSummary {
    explicit ClientSummary(const Client* c)
        : uuid(c->getUUID()),
          remote(c->session()->remote()),
          local(c->session()->local()),
          sourceClient(c->session()->getSourceRemoteEndpoint()),
          id(c->session()->id()),
          isLoadBalanced(c->session()->isConnectedToLoadBalancerPort()),
          isPriority(c->session()->isConnectedToPriorityPort()),
          isProxyUnixSock(c->session()->isConnectedToProxyUnixSocket()) {}

    friend logv2::DynamicAttributes logAttrs(const ClientSummary& m) {
        logv2::DynamicAttributes attrs;
        attrs.add("remote", m.remote);
        attrs.add("isLoadBalanced", m.isLoadBalanced);
        attrs.add("isProxyUnixSock", m.isProxyUnixSock);
        if (m.isLoadBalanced || m.isProxyUnixSock) {
            attrs.add("sourceClient", m.sourceClient);
        }
        if (gFeatureFlagDedicatedPortForPriorityOperations.isEnabled()) {
            attrs.add("isPriority", m.isPriority);
        }
        attrs.add("uuid", m.uuid);
        attrs.add("connectionId", m.id);
        attrs.add("local", m.local);

        return attrs;
    }

    UUID uuid;
    HostAndPort remote;
    HostAndPort local;
    HostAndPort sourceClient;
    SessionId id;
    bool isLoadBalanced;
    bool isPriority;
    bool isProxyUnixSock;
};

bool quiet() {
    return serverGlobalParams.quiet.load();
}

bool isAtSessionLimit(std::size_t openSessions,
                      std::size_t maxOpenSessions,
                      bool isPrivilegedSession) {
    return (openSessions >= maxOpenSessions ||
            MONGO_unlikely(rejectNewNonPriorityConnections.shouldFail())) &&
        !isPrivilegedSession;
}

boost::optional<std::size_t> calculateSafeConnectionLimit() {
    invariant(gMemoryCapPercentageForPreAuthBuffers > 0 &&
              gMemoryCapPercentageForPreAuthBuffers <= 100);
    if (gMemoryCapPercentageForPreAuthBuffers == 100) {
        return {};
    }

    const auto maxPreAuthBufferSizeBytes = gPreAuthMaximumMessageSizeBytes.load();
    const auto totalMemoryBytes = ProcessInfo::getMemSizeBytes();
    const auto maxMemoryForPreAuthBuffersBytes =
        (totalMemoryBytes * gMemoryCapPercentageForPreAuthBuffers) / 100;

    return maxMemoryForPreAuthBuffersBytes / maxPreAuthBufferSizeBytes;
}

/**
 * Limit maximum sessions to `serverGlobalParams.maxConns`.
 *
 * Furthermore, on non-Windows, the max number of open connections is automatically
 * capped to 80% of half the open file limit. Half to account for the two file
 * descriptors for each open connection (a second file descriptor is needed to make clients
 * notifable through eventfd) and 80% to pad for descriptors unrelated to connections, such as for
 * collections.
 */
std::size_t getSupportedMax() {
    const auto supportedMax = ([] {
#ifdef _WIN32
        return serverGlobalParams.maxConns;
#else
        struct rlimit limit;
        MONGO_verify(getrlimit(RLIMIT_NOFILE, &limit) == 0);
        const auto openFileLimit = limit.rlim_cur / 2;
        const auto max = static_cast<std::size_t>(openFileLimit * .8);

        LOGV2_DEBUG(22940,
                    1,
                    "file descriptor and connection resource limits",
                    "hard"_attr = limit.rlim_max,
                    "soft"_attr = limit.rlim_cur,
                    "conn"_attr = max);

        return std::min(max, serverGlobalParams.maxConns);
#endif
    })();

    // If we asked for more connections than supported, inform the user.
    if (supportedMax < serverGlobalParams.maxConns &&
        serverGlobalParams.maxConns != DEFAULT_MAX_CONN) {
        LOGV2(22941, " --maxConns too high", "limit"_attr = supportedMax);
    }

    const auto safeConnectionLimit = calculateSafeConnectionLimit();
    if (safeConnectionLimit && *safeConnectionLimit < supportedMax) {
        LOGV2_WARNING(
            11621101,
            "Overriding max connections to honor `capMemoryConsumptionForPreAuthBuffers` settings",
            "limit"_attr = *safeConnectionLimit);
        return *safeConnectionLimit;
    }

    return supportedMax;
}

auto& peerEstablishedTimeGauge() {
    static auto& gauge = otel::metrics::MetricsService::instance().createInt64Gauge<int64_t>(
        otel::metrics::MetricNames::kReplicationPrimaryPeerEstablishedTime,
        "Time at which the current session for this ID was established. Set to 0 if no session",
        otel::metrics::MetricUnit::kMilliseconds,
        replicationIdAttribute());
    return gauge;
}
}  // namespace

/**
 * Container implementation for currently active sessions.
 * Structurally this behaves like an STL map<Client*, SessionWorkflow*>
 * with additional machinery to manage concurrency.
 */
class SessionManagerCommon::Sessions {
public:
    Sessions() {
        ObservableMutexRegistry::get().add("sessionManagerCommonSessionsMutex", _mutex);
    }
    struct Entry {
        explicit Entry(std::shared_ptr<SessionWorkflow> workflow) : workflow{std::move(workflow)} {}
        std::shared_ptr<SessionWorkflow> workflow;
        ClientSummary summary{workflow->client()};
    };
    using ByClientMap = stdx::unordered_map<Client*, Entry>;
    using iterator = ByClientMap::iterator;

    /** A proxy object providing properly synchronized Sessions accessors. */
    class SyncToken {
    public:
        explicit SyncToken(Sessions* src) : _src{src}, _lk{_src->_mutex} {}

        /** Run `f(workflow)` for each `SessionWorkflow& workflow`, in an unspecified order. */
        template <typename F>
        void forEach(F&& f) {
            for (auto& e : _src->_byClient) {
                f(*e.second.workflow);
            }
        }

        /**
         * Waits for Sessions to drain, possibly unlocking and relocking its
         * Mutex. SyncToken holds exclusive access to a Sessions object before
         * and after this function call, but not during.
         */
        bool waitForEmpty(Date_t deadline) {
            return _src->_cv.wait_until(
                _lk, deadline.toSystemTimePoint(), [&] { return _src->_byClient.empty(); });
        }

        iterator insert(std::shared_ptr<transport::SessionWorkflow> workflow) {
            Client* cli = workflow->client();
            auto [it, ok] = _src->_byClient.insert({cli, Entry(std::move(workflow))});
            invariant(ok);
            _src->_created.fetchAndAdd(1);
            _onSizeChange();
            return it;
        }

        void erase(iterator it) {
            _src->_byClient.erase(it);
            _onSizeChange();
        }

        iterator find(Client* client) const {
            auto iter = _src->_byClient.find(client);
            invariant(iter != _src->_byClient.end());
            return iter;
        }

        std::size_t size() const {
            return _src->_byClient.size();
        }

        std::size_t created() const {
            return _src->_created.load();
        }

    private:
        void _onSizeChange() {
            _src->_size.store(_src->_byClient.size());
            _src->_cv.notify_all();
        }

        Sessions* _src;
        std::unique_lock<ObservableMutex<std::mutex>> _lk;
    };

    /** Returns a proxy object providing synchronized mutable access to the Sessions object. */
    SyncToken sync() {
        return SyncToken(this);
    }

    std::size_t size() const {
        return _size.load();
    }

    std::size_t created() const {
        return _created.load();
    }

    void incrementRejected() {
        _rejected.fetchAndAdd(1);
    }

    std::size_t rejected() const {
        return _rejected.load();
    }

    mutable ObservableMutex<std::mutex> _mutex;
    stdx::condition_variable _cv;      ///< notified on `_byClient` changes.
    Atomic<std::size_t> _size{0};      ///< Kept in sync with `_byClient.size()`
    Atomic<std::size_t> _created{0};   ///< Increases with each `insert` call.
    Atomic<std::size_t> _rejected{0};  ///< Used to record when a session is rejected.
    ByClientMap _byClient;             ///< guarded by `_mutex`
};

SessionManagerCommon::SessionManagerCommon(ServiceContext* svcCtx)
    : SessionManagerCommon(svcCtx, std::vector<std::shared_ptr<ClientTransportObserver>>()) {}

// Helper for single observer constructor.
// std::initializer_list uses copy semantics, so we can't just call the vector version with:
// `{std::make_unique<MyObserver>()}`.
// Instead, construct with an empty array then push our singular one in.
SessionManagerCommon::SessionManagerCommon(ServiceContext* svcCtx,
                                           std::shared_ptr<ClientTransportObserver> observer)
    : SessionManagerCommon(svcCtx) {
    invariant(observer);
    _observers.push_back(std::move(observer));
}

SessionManagerCommon::SessionManagerCommon(
    ServiceContext* svcCtx, std::vector<std::shared_ptr<ClientTransportObserver>> observers)
    : _svcCtx(svcCtx),
      _maxOpenSessions(getSupportedMax()),
      _sessions(std::make_unique<Sessions>()),
      _observers(std::move(observers)) {}

SessionManagerCommon::~SessionManagerCommon() = default;

CancellationToken SessionManagerCommon::getShutdownToken() {
    return _shutdownSource.token();
}

void SessionManagerCommon::startSession(std::shared_ptr<Session> session) {
    _startSession(std::move(session), true);
}

void SessionManagerCommon::startAdmittedSession(std::shared_ptr<Session> session) {
    _startSession(std::move(session), false);
}

void SessionManagerCommon::_startSession(std::shared_ptr<Session> session, bool enforceLimit) {
    invariant(session);
    invariant(session->isIngress());

    IngressHandshakeMetrics::get(*session).onSessionStarted(_svcCtx->getTickSource());

    if (enforceLimit) {
        session->setIsPrivileged(isPrivileged(*session));
    }
    const bool isPrivilegedSession = session->isPrivileged();
    const bool verbose = !quiet();

    auto service = _svcCtx->getService();

    auto uniqueClient = service->makeClient(getClientThreadName(*session), session);
    auto client = uniqueClient.get();

    std::shared_ptr<transport::SessionWorkflow> workflow;
    {
        auto sync = _sessions->sync();
        if (enforceLimit && isAtSessionLimit(sync.size(), _maxOpenSessions, isPrivilegedSession)) {
            _sessions->incrementRejected();
            if (verbose) {
                ClientSummary cs(client);
                LOGV2(22942,
                      "Connection refused because there are too many open connections",
                      logv2::DynamicAttributes{logAttrs(cs), "connectionCount"_attr = sync.size()});
            }
            session->end();
            return;
        }

        configureServiceExecutorContext(*client, isPrivilegedSession);

        workflow = SessionWorkflow::make(std::move(uniqueClient));
        auto iter = sync.insert(workflow);
        if (verbose) {
            LOGV2(22943,
                  "Connection accepted",
                  logv2::DynamicAttributes{logAttrs(iter->second.summary),
                                           "connectionCount"_attr = sync.size()});
        }
    }

    onClientConnect(client);
    for (auto&& observer : _observers) {
        observer->onClientConnect(client);
    }

    workflow->start();
}

bool SessionManagerCommon::refuseIfAtSessionLimit(Session& session,
                                                  std::size_t admittedNotStarted) {
    const auto openSessions = _sessions->size() + admittedNotStarted;
    const bool privileged = isPrivileged(session);
    if (!isAtSessionLimit(openSessions, _maxOpenSessions, privileged)) {
        session.setIsPrivileged(privileged);
        return false;
    }
    _sessions->incrementRejected();
    if (!quiet()) {
        LOGV2(13921805,
              "Connection refused before establishment because there are too many open "
              "connections",
              "remote"_attr = session.remote(),
              "sourceClient"_attr = session.getSourceRemoteEndpoint(),
              "connectionId"_attr = session.id(),
              "connectionCount"_attr = openSessions);
    }
    return true;
}

void SessionManagerCommon::endAllSessions(Client::TagMask tags) {
    _sessions->sync().forEach([&](auto&& workflow) { workflow.terminateIfTagsDontMatch(tags); });
}

void SessionManagerCommon::endAllSessionsNoTagMask() {
    _sessions->sync().forEach([&](auto&& workflow) { workflow.terminate(); });
}

bool SessionManagerCommon::shutdown(Milliseconds timeout) {
    // Cancel the shutdown token before draining sessions. Any egress-response rate-limiter waiter
    // parked on a session thread polls this token and returns InterruptedAtShutdown within one poll
    // slice, so the egress path never blocks shutdown for longer than that slice.
    _shutdownSource.cancel();

#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
    static constexpr bool kSanitizerBuild = true;
#else
    static constexpr bool kSanitizerBuild = false;
#endif

    // When running under address sanitizer, we get false positive leaks due to disorder around
    // the lifecycle of a connection and request. When we are running under ASAN, we try a lot
    // harder to dry up the server from active connections before going on to really shut down.
    // In non-sanitizer builds, a feature flag can enable a true shutdown anyway. We use the
    // flag to identify these shutdown problems in testing.
    if (kSanitizerBuild || gJoinIngressSessionsOnShutdown) {
        const auto result = shutdownAndWait(timeout);
        invariant(result || !gJoinIngressSessionsOnShutdown,
                  fmt::format("Shutdown did not complete within {}ms", timeout.count()));
        return result;
    }

    return true;
}
bool SessionManagerCommon::shutdownAndWait(Milliseconds timeout) {
    auto deadline = _svcCtx->getPreciseClockSource()->now() + timeout;

    // Issue a terminate to all sessions, then wait for them to drain.
    // If there are undrained sessions after the deadline, shutdown continues.
    LOGV2(6367401, "Shutting down service entry point and waiting for sessions to join");

    bool drainedAll;
    {
        auto sync = _sessions->sync();
        sync.forEach([&](auto&& workflow) { workflow.terminate(); });
        drainedAll = sync.waitForEmpty(deadline);
        if (!drainedAll) {
            LOGV2(22947,
                  "Shutdown: some sessions not drained after deadline. Continuing shutdown",
                  "sessions"_attr = sync.size());
        } else {
            LOGV2(22946, "Shutdown: all sessions drained");
        }
    }

    return drainedAll;
}

bool SessionManagerCommon::waitForNoSessions(Milliseconds timeout) {
    auto deadline = _svcCtx->getPreciseClockSource()->now() + timeout;
    LOGV2(5342100, "Waiting for all sessions to conclude", "deadline"_attr = deadline);

    return _sessions->sync().waitForEmpty(deadline);
}

std::size_t SessionManagerCommon::numOpenSessions() const {
    return _sessions->size();
}

std::vector<std::pair<SessionId, std::string>> SessionManagerCommon::getOpenSessionIDs() const {
    std::vector<std::pair<SessionId, std::string>> sessions;

    _sessions->sync().forEach([&](auto&& workflow) {
        if (workflow.client()->session()) {
            sessions.push_back({workflow.client()->session()->id(),
                                workflow.client()->session()->toBSON().toString()});
        }
    });

    return sessions;
}

std::size_t SessionManagerCommon::numCreatedSessions() const {
    return _sessions->created();
}

std::size_t SessionManagerCommon::numRejectedSessions() const {
    return _sessions->rejected();
}

void SessionManagerCommon::onLoadBalancerPeerSet(bool isLoadBalancerPeer) {
    if (isLoadBalancerPeer) {
        _loadBalancedSessions.increment();
    } else {
        _loadBalancedSessions.decrement();
    }
}

void SessionManagerCommon::endSessionByClient(Client* client) {
    onClientDisconnect(client);
    for (auto&& observer : _observers) {
        observer->onClientDisconnect(client);
    }

    {
        std::lock_guard lk(*client);
        ServiceExecutorContext::reset(client);
    }
    auto sync = _sessions->sync();
    auto iter = sync.find(client);
    auto summary = iter->second.summary;
    iter->second.workflow->terminate();
    sync.erase(iter);
    if (!quiet()) {
        LOGV2(22944,
              "Connection ended",
              logv2::DynamicAttributes{logAttrs(summary), "connectionCount"_attr = sync.size()});
    }
}

SessionManagerCommon::SessionStats SessionManagerCommon::getSessionStats() const {
    return {
        .numOpenSessions = static_cast<int64_t>(numOpenSessions()),
        .maxOpenSessions = static_cast<int64_t>(maxOpenSessions()),
        .numCreatedSessions = static_cast<int64_t>(numCreatedSessions()),
        .numRejectedSessions = static_cast<int64_t>(numRejectedSessions()) +
            _sessionEstablishmentRateLimiter.rejected(),
        .numActiveOperations = static_cast<int64_t>(getActiveOperations()),

        .numLoadBalancedSessions = _loadBalancedSessions.get(),
        .numPrioritySessions = _prioritySessions.get(),
        .numPrivilegedSessions = _privilegedSessions.get(),
    };
}

void SessionManagerCommon::onClientConnect(Client* client) {
    auto session = client->session();
    // isLoadBalancerPeer can only be set here if the clientIsLoadBalancedPeer failpoint is enabled.
    if (MONGO_unlikely(session && session->isLoadBalancerPeer())) {
        _loadBalancedSessions.increment();
    }
    if (session && session->isConnectedToPriorityPort()) {
        _prioritySessions.increment();
    }
    if (session && session->isPrivileged()) {
        _privilegedSessions.increment();
    }
}

void SessionManagerCommon::onClientDisconnect(Client* client) {
    auto session = client->session();
    if (session && session->isLoadBalancerPeer()) {
        _loadBalancedSessions.decrement();
    }
    if (session && session->isConnectedToPriorityPort()) {
        _prioritySessions.decrement();
    }
    if (session && session->isPrivileged()) {
        _privilegedSessions.decrement();
    }
    if (session) {
        if (getConnectionPurpose(session.get()) != ConnectionPurpose::kReplication) {
            return;
        }
        const auto id = getReplicationId(session.get());
        invariant(id.has_value());
        std::scoped_lock lock(_replicationPeerMutex);
        _replicationPeerSlots.reset(id.value());
        peerEstablishedTimeGauge().set(0, {id.value()});
    }
}

bool SessionManagerCommon::isPrivileged(const Session& session) const {
    serverGlobalParams.maxIncomingConnsOverride.refreshSnapshot(maxIncomingConnsOverride);
    return session.isConnectedToPriorityPort() ||
        (maxIncomingConnsOverride && session.isExemptedByCIDRList(*maxIncomingConnsOverride));
}

void SessionManagerCommon::markReplicationSession(Client* client) {
    auto& session = client->session();
    if (!session) {
        return;
    }
    auto& purpose = getConnectionPurpose(session.get());
    if (purpose == ConnectionPurpose::kReplication) {
        return;
    }
    purpose = ConnectionPurpose::kReplication;

    std::scoped_lock lock(_replicationPeerMutex);
    for (size_t i = 0; i < _replicationPeerSlots.size(); i++) {
        if (!_replicationPeerSlots.test(i)) {
            _replicationPeerSlots.set(i);
            getReplicationId(session.get()) = i;
            peerEstablishedTimeGauge().set(
                _svcCtx->getFastClockSource()->now().toMillisSinceEpoch(), {i});
            if (auto* tl = session->getTransportLayer()) {
                tl->registerReplicationSession(session);
            }
            return;
        }
    }
    LOGV2_WARNING(
        13439300,
        "All replication peer slots are full, unsetting connection purpose for marked session");
    purpose = ConnectionPurpose::kDefault;
}
}  // namespace mongo::transport
