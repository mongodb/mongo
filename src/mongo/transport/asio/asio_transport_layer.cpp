// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/transport/asio/asio_transport_layer.h"

#include "mongo/transport/reactor_options.h"

#include <fstream>
#include <functional>

#include <fmt/format.h>

#ifdef __linux__
#include <netinet/tcp.h>
#endif

#include "mongo/base/system_error.h"
#include "mongo/config.h"
#include "mongo/db/commands/server_status/histogram_server_status_metric.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context.h"
#include "mongo/db/sharding_environment/sharding_feature_flags_gen.h"
#include "mongo/db/stats/counters.h"
#include "mongo/logv2/log.h"
#include "mongo/transport/asio/asio_tcp_fast_open.h"
#include "mongo/transport/asio/asio_utils.h"
#include "mongo/transport/message_filter_hooks.h"
#include "mongo/transport/secl_feature_flag_gen.h"
#include "mongo/transport/service_entry_point.h"
#include "mongo/transport/session_establishment_rate_limiter.h"
#include "mongo/transport/transport_options_gen.h"
#include "mongo/util/active_exception_witness.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/concurrency/thread_pool.h"
#include "mongo/util/errno_util.h"
#include "mongo/util/executor_stats.h"
#include "mongo/util/net/hostandport.h"
#include "mongo/util/net/sockaddr.h"
#include "mongo/util/net/socket_utils.h"
#include "mongo/util/net/ssl_manager.h"
#include "mongo/util/net/ssl_options.h"
#include "mongo/util/options_parser/startup_options.h"
#include "mongo/util/processinfo.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/strong_weak_finish_line.h"
#include "mongo/util/timer.h"

#include <chrono>
#include <type_traits>

#include <asio/io_context.hpp>
#include <asio/is_executor.hpp>
#include <asio/system_timer.hpp>
#include <boost/algorithm/string.hpp>
#include <boost/filesystem/operations.hpp>

#ifdef MONGO_CONFIG_SSL
#include "mongo/util/net/ssl.hpp"
#endif

// asio_session.h has some header dependencies that require it to be the last header.

#ifdef __linux__
#include "mongo/transport/asio/asio_networking_baton.h"
#endif

#include "mongo/transport/asio/asio_session.h"
#include "mongo/transport/asio/asio_session_impl.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kNetwork


// The default member-function-detection-based implementation of `asio::is_executor` involves
// inheriting from the target type; but our target type, `AsioReactor`, is `final`.
// Instead, forward declare `AsioReactor` and then explicitly mark `AsioReactor` as an executor
// by providing a full specialization of `asio::is_executor`.
namespace mongo {
namespace transport {
class AsioReactor;
class WrappedEndpoint;
class WrappedResolver;
}  // namespace transport
}  // namespace mongo
namespace asio {
template <>
struct is_executor<mongo::transport::AsioReactor> : public std::true_type {};
}  // namespace asio

namespace mongo {
namespace transport {

namespace {

using ReuseAddrOption = SocketOption<SOL_SOCKET, SO_REUSEADDR>;
using IPV6OnlyOption = SocketOption<IPPROTO_IPV6, IPV6_V6ONLY>;

#ifdef __linux__
using TcpInfoOption = SocketOption<IPPROTO_TCP, TCP_INFO, tcp_info>;
#endif  // __linux__

const Seconds kSessionShutdownTimeout{10};
#ifndef _WIN32
constexpr int kProxyUnixDomainSocketPerms = S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP;
#endif

std::set<mongo::transport::WrappedEndpoint> getEndpoints(
    const std::vector<int>& ports,
    const std::vector<std::string>& listenAddrs,
    const WrappedResolver& resolver,
    const AsioTransportLayer::Options& listenerOptions);

bool shouldDiscardSocketDueToLostConnectivity(AsioSession::GenericSocket& peerSocket) {
#ifdef __linux__
    if (gPessimisticConnectivityCheckForAcceptedConnections.load()) {
        auto swEvents = pollASIOSocket(peerSocket, POLLRDHUP | POLLHUP, Milliseconds::zero());
        if (MONGO_unlikely(!swEvents.isOK())) {
            const auto err = swEvents.getStatus();
            if (err.code() != ErrorCodes::NetworkTimeout) {
                LOGV2_DEBUG(10158100, 3, "Error checking socket connectivity", "error"_attr = err);
                return true;
            }
        } else if (MONGO_unlikely(swEvents.getValue() & (POLLRDHUP | POLLHUP))) {
            LOGV2_DEBUG(10158101, 3, "Client has closed the socket before server reading from it");
            return true;
        }
    }
#endif  // __linux__
    return false;
}
}  // namespace

MONGO_FAIL_POINT_DEFINE(asioTransportLayerAsyncConnectTimesOut);
MONGO_FAIL_POINT_DEFINE(asioTransportLayerDelayConnection);
MONGO_FAIL_POINT_DEFINE(asioTransportLayerHangBeforeAcceptCallback);
MONGO_FAIL_POINT_DEFINE(asioTransportLayerHangDuringAcceptCallback);
MONGO_FAIL_POINT_DEFINE(asioTransportLayerHangAtListenerStart);

#ifdef MONGO_CONFIG_SSL
SSLConnectionContext::~SSLConnectionContext() = default;
#endif

class AsioReactorTimer final : public ReactorTimer {
public:
    using TimerType = synchronized_value<asio::system_timer>;
    explicit AsioReactorTimer(asio::io_context& ctx)
        : _timer(std::make_shared<TimerType>(asio::system_timer(ctx))) {}

    ~AsioReactorTimer() override {
        // The underlying timer won't get destroyed until the last promise from _asyncWait
        // has been filled, so cancel the timer so our promises get fulfilled
        cancel();
    }

    void cancel(const BatonHandle& baton = nullptr) override {
        // If we have a baton try to cancel that.
        if (baton && baton->networking() && baton->networking()->cancelTimer(*this)) {
            LOGV2_DEBUG(23010, 2, "Canceled via baton, skipping asio cancel.");
            return;
        }

        // Otherwise there could be a previous timer that was scheduled normally.
        (**_timer)->cancel();
    }


    Future<void> waitUntil(Date_t expiration, const BatonHandle& baton = nullptr) override {
        if (static_cast<asio::io_context&>((**_timer)->get_executor().context()).stopped()) {
            return Future<void>::makeReady(
                Status(ErrorCodes::ShutdownInProgress,
                       "The reactor associated with this timer has been shutdown"));
        }
        if (baton && baton->networking()) {
            return _asyncWait([&] { return baton->networking()->waitUntil(*this, expiration); },
                              baton);
        } else {
            return _asyncWait([&] { (**_timer)->expires_at(expiration.toSystemTimePoint()); });
        }
    }

private:
    template <typename ArmTimerCb>
    Future<void> _asyncWait(ArmTimerCb&& armTimer) {
        try {
            cancel();

            armTimer();
            return (**_timer)
                ->async_wait(UseFuture{})
                .tapError([timer = _timer](const Status& status) {
                    if (status != ErrorCodes::CallbackCanceled) {
                        LOGV2_DEBUG(23011, 2, "Timer received error", "error"_attr = status);
                    }
                });

        } catch (asio::system_error& ex) {
            return futurize(ex.code());
        }
    }

    template <typename ArmTimerCb>
    Future<void> _asyncWait(ArmTimerCb&& armTimer, const BatonHandle& baton) {
        cancel(baton);

        auto pf = makePromiseFuture<void>();
        armTimer().getAsync([p = std::move(pf.promise)](Status status) mutable {
            if (status.isOK()) {
                p.emplaceValue();
            } else {
                p.setError(status);
            }
        });

        return std::move(pf.future);
    }

    std::shared_ptr<TimerType> _timer;
};

class AsioReactor final : public Reactor {
public:
    AsioReactor() : AsioReactor{ReactorOptions{}} {}

    explicit AsioReactor(ReactorOptions options)
        : _stats(&_tickSource, options.alwaysEmitFullHistogram) {}

    void run() override {
        try {
            ThreadIdGuard threadIdGuard(this);
            const auto work = asio::make_work_guard(_ioContext);
            _ioContext.run();
        } catch (...) {
            auto status = exceptionToStatus();
            LOGV2_FATAL(10470501, "Unable to start an ASIO reactor", "error"_attr = status);
        }
    }

    void stop() override {
        _ioContext.stop();
    }

    void drain() override {
        ThreadIdGuard threadIdGuard(this);
        _ioContext.restart();
        /**
         * Do a single drain before setting the bit that prevents further scheduling because some
         * outstanding work might spawn and schedule additional work. Once all the current and
         * immediately subsequent work is drained, we can set the flag that prevents further
         * scheduling. Then, we drain once more to catch any stragglers that got scheduled between
         * returning from poll and setting the _closedForScheduling bit.
         */
        do {
            while (_ioContext.poll()) {
                LOGV2_DEBUG(23012, 2, "Draining remaining work in reactor.");
            }
        } while (!_closedForScheduling.swap(true));
        _ioContext.stop();
    }

    std::unique_ptr<ReactorTimer> makeTimer() override {
        return std::make_unique<AsioReactorTimer>(_ioContext);
    }

    std::chrono::system_clock::time_point systemTime() override {
        return asio::system_timer::clock_type::now();
    }

    void schedule(Task task) override {
        if (_closedForScheduling.load()) {
            task({ErrorCodes::ShutdownInProgress, "Shutdown in progress"});
        } else {
            asio::post(_ioContext,
                       [task = _stats.wrapTask(std::move(task))] { task(Status::OK()); });
        }
    }

    operator asio::io_context&() {
        return _ioContext;
    }

    using executor_type = asio::io_context::executor_type;

    executor_type get_executor() {
        return _ioContext.get_executor();
    }

    void appendStats(BSONObjBuilder& bob, bool forServerStatus) const override {
        _stats.serialize(&bob, forServerStatus);
    }

private:
    ReactorTickSource _tickSource{this};

    ExecutorStats _stats;

    asio::io_context _ioContext;

    Atomic<bool> _closedForScheduling{false};
};

AsioTransportLayer::Options::Options(const ServerGlobalParams* params)
    : port(params->port),
      ipList(params->bind_ips),
#ifndef _WIN32
      useUnixSockets(!params->noUnixSocket),
      unixProxySocketPrefix{params->proxySocketPrefix},
#endif
      enableIPv6(params->enableIPv6),
      maxConns(params->maxConns) {
}

AsioTransportLayer::TimerService::TimerService(Options opt)
    : _reactor(std::make_shared<AsioReactor>()) {
    if (opt.spawn)
        _spawn = std::move(opt.spawn);
}

AsioTransportLayer::TimerService::~TimerService() {
    stop();
}

void AsioTransportLayer::TimerService::start() {
    // Skip the expensive lock acquisition and `compareAndSwap` in the common path.
    if (MONGO_likely(_state.load() != State::kInitialized))
        return;

    // The following ensures only one thread continues to spawn a thread to run the reactor. It also
    // ensures concurrent `start()` and `stop()` invocations are serialized. Holding the lock
    // guarantees that the following runs either before or after running `stop()`. Note that using
    // `compareAndSwap` while holding the lock is for simplicity and not necessary.
    auto lk = std::lock_guard(_mutex);
    auto precondition = State::kInitialized;
    if (_state.compareAndSwap(&precondition, State::kStarted)) {
        _thread = _spawn([reactor = _reactor] {
            if (!serverGlobalParams.quiet.load()) {
                LOGV2_INFO(5490002, "Started a new thread for the timer service");
            }

            reactor->run();

            if (!serverGlobalParams.quiet.load()) {
                LOGV2_INFO(5490003, "Returning from the timer service thread");
            }
        });
    }
}

void AsioTransportLayer::TimerService::stop() {
    // It's possible for `stop()` to be called without `start()` having been called (or for them to
    // be called concurrently), so we only proceed with stopping the reactor and joining the thread
    // if we've already transitioned to the `kStarted` state.
    auto lk = std::lock_guard(_mutex);
    if (_state.swap(State::kStopped) != State::kStarted)
        return;

    _reactor->stop();
    _thread.join();
}

std::unique_ptr<ReactorTimer> AsioTransportLayer::TimerService::makeTimer() {
    return _getReactor()->makeTimer();
}

Date_t AsioTransportLayer::TimerService::now() {
    return _getReactor()->now();
}

Reactor* AsioTransportLayer::TimerService::_getReactor() {
    // TODO SERVER-57253 We can start this service as part of starting `AsioTransportLayer`.
    // Then, we can remove the following invocation of `start()`.
    start();
    return _reactor.get();
}

AsioTransportLayer::AsioTransportLayer(const AsioTransportLayer::Options& opts,
                                       std::unique_ptr<SessionManager> sessionManager)
    : _ingressReactor(std::make_shared<AsioReactor>()),
      _egressReactor(std::make_shared<AsioReactor>()),
      _tlsHandshakePool([] {
          ThreadPool::Options opts;
          opts.poolName = "TLSHandshakePool";
          opts.threadNamePrefix = "TLSHandshake";
          opts.minThreads = 1;
          opts.maxThreads = 1;
          auto pool = std::make_shared<ThreadPool>(std::move(opts));
          pool->startup();
          return pool;
      }()),
      _sessionManager(std::move(sessionManager)),
      _listenerOptions(opts),
      _timerService(std::make_unique<TimerService>()),
      _listenerProcessingTimes(
          HistogramServerStatusMetric::computeBounds<Microseconds>(10, Microseconds{1}, 5)),
      _seclEnabled(feature_flags::gFeatureFlagSessionEstablishmentConcurrencyLimiter.isEnabled() &&
                   gSessionEstablishmentConcurrencyLimiterEnabled),
      _establishmentTimes(
          HistogramServerStatusMetric::computeBounds<Microseconds>(12, Microseconds{10}, 4)),
      _listenerInterfaceMainPort(
          std::make_unique<ListenerInterface>(_mutex, std::make_shared<AsioReactor>(), this)),
      _listenerInterfacePriorityPort(
          opts.priorityPort
              ? std::make_unique<ListenerInterface>(_mutex, std::make_shared<AsioReactor>(), this)
              : nullptr) {
    uassert(ErrorCodes::InvalidOptions,
            "Unable to start AsioTransportLayer for ingress without a SessionManager",
            _sessionManager || !_listenerOptions.isIngress());
}

AsioTransportLayer::~AsioTransportLayer() = default;

struct AsioTransportLayer::AcceptorRecord {
    AcceptorRecord(SockAddr address, GenericAcceptor acceptor)
        : address(std::move(address)), acceptor(std::move(acceptor)) {}

    SockAddr address;
    GenericAcceptor acceptor;
    // Whether connections accepted here must begin with a PROXY protocol header, i.e. whether this
    // is the load balancer port or a proxy unix domain socket.
    bool expectsProxyHeader = false;
    ListenerInterface* listener = nullptr;
    // Tracks the amount of incoming connections waiting to be accepted by the server on this
    // acceptor.
    Atomic<int> backlogQueueDepth{0};
};

class WrappedEndpoint {
public:
    using Endpoint = asio::generic::stream_protocol::endpoint;

    explicit WrappedEndpoint(const asio::ip::basic_resolver_entry<asio::ip::tcp>& source)
        : _str(str::stream() << source.endpoint().address().to_string() << ":"
                             << source.service_name()),
          _endpoint(source.endpoint()) {}

#ifndef _WIN32
    explicit WrappedEndpoint(const asio::local::stream_protocol::endpoint& source)
        : _str(source.path()), _endpoint(source) {}
#endif

    WrappedEndpoint() = default;

    Endpoint* operator->() {
        return &_endpoint;
    }

    const Endpoint* operator->() const {
        return &_endpoint;
    }

    Endpoint& operator*() {
        return _endpoint;
    }

    const Endpoint& operator*() const {
        return _endpoint;
    }

    bool operator<(const WrappedEndpoint& rhs) const {
        return _endpoint < rhs._endpoint;
    }

    const std::string& toString() const {
        return _str;
    }

    sa_family_t family() const {
        return _endpoint.data()->sa_family;
    }

private:
    std::string _str;
    Endpoint _endpoint;
};

using Resolver = asio::ip::tcp::resolver;
class WrappedResolver {
public:
    using Flags = Resolver::flags;
    using EndpointVector = std::vector<WrappedEndpoint>;

    explicit WrappedResolver(asio::io_context& ioCtx) : _resolver(ioCtx) {}

    StatusWith<EndpointVector> resolve(const HostAndPort& peer, bool enableIPv6) {
        if (auto unixEp = _checkForUnixSocket(peer)) {
            return *unixEp;
        }

        // We always want to resolve the "service" (port number) as a numeric.
        //
        // We intentionally don't set the Resolver::address_configured flag because it might prevent
        // us from connecting to localhost on hosts with only a loopback interface
        // (see SERVER-1579).
        const auto flags = Resolver::numeric_service;

        // We resolve in two steps, the first step tries to resolve the hostname as an IP address -
        // that way if there's a DNS timeout, we can still connect to IP addresses quickly.
        // (See SERVER-1709)
        //
        // Then, if the numeric (IP address) lookup failed, we fall back to DNS or return the error
        // from the resolver.
        return _resolve(peer, flags | Resolver::numeric_host, enableIPv6)
            .onError([=, this](Status) { return _resolve(peer, flags, enableIPv6); })
            .getNoThrow();
    }

    Future<EndpointVector> asyncResolve(const HostAndPort& peer, bool enableIPv6) {
        if (auto unixEp = _checkForUnixSocket(peer)) {
            return *unixEp;
        }

        // We follow the same numeric -> hostname fallback procedure as the synchronous resolver
        // function for setting resolver flags (see above).
        const auto flags = Resolver::numeric_service;
        return _asyncResolve(peer, flags | Resolver::numeric_host, enableIPv6)
            .onError([=, this](Status) { return _asyncResolve(peer, flags, enableIPv6); });
    }

    void cancel() {
        _resolver.cancel();
    }

private:
    boost::optional<EndpointVector> _checkForUnixSocket(const HostAndPort& peer) {
#ifndef _WIN32
        if (isUnixDomainSocket(peer.host())) {
            asio::local::stream_protocol::endpoint ep(peer.host());
            return EndpointVector{WrappedEndpoint(ep)};
        }
#endif
        return boost::none;
    }

    Future<EndpointVector> _resolve(const HostAndPort& peer, Flags flags, bool enableIPv6) {
        std::error_code ec;
        auto port = std::to_string(peer.port());
        Results results;
        if (enableIPv6) {
            results = _resolver.resolve(peer.host(), port, flags, ec);
        } else {
            results = _resolver.resolve(asio::ip::tcp::v4(), peer.host(), port, flags, ec);
        }

        if (ec) {
            return _makeFuture(errorCodeToStatus(ec, "resolve"), peer);
        } else {
            return _makeFuture(results, peer);
        }
    }

    Future<EndpointVector> _asyncResolve(const HostAndPort& peer, Flags flags, bool enableIPv6) {
        auto port = std::to_string(peer.port());
        Future<Results> ret;
        if (enableIPv6) {
            ret = _resolver.async_resolve(peer.host(), port, flags, UseFuture{});
        } else {
            ret =
                _resolver.async_resolve(asio::ip::tcp::v4(), peer.host(), port, flags, UseFuture{});
        }

        return std::move(ret)
            .onError([this, peer](Status status) { return _checkResults(status, peer); })
            .then([this, peer](Results results) { return _makeFuture(results, peer); });
    }

    using Results = Resolver::results_type;
    StatusWith<Results> _checkResults(StatusWith<Results> results, const HostAndPort& peer) {
        if (!results.isOK()) {
            return Status{ErrorCodes::HostNotFound,
                          str::stream() << "Could not find address for " << peer << ": "
                                        << results.getStatus()};
        } else if (results.getValue().empty()) {
            return Status{ErrorCodes::HostNotFound,
                          str::stream() << "Could not find address for " << peer};
        } else {
            return results;
        }
    }

    Future<EndpointVector> _makeFuture(StatusWith<Results> results, const HostAndPort& peer) {
        results = _checkResults(std::move(results), peer);
        if (!results.isOK()) {
            return results.getStatus();
        } else {
            auto& epl = results.getValue();
            return EndpointVector(epl.begin(), epl.end());
        }
    }

    Resolver _resolver;
};

std::set<mongo::transport::WrappedEndpoint> getEndpoints(
    const std::vector<int>& ports,
    const std::vector<std::string>& listenAddrs,
    WrappedResolver& resolver,
    const AsioTransportLayer::Options& listenerOptions) {
    std::set<mongo::transport::WrappedEndpoint> endpoints;
    for (const auto& port : ports) {
        for (const auto& listenAddr : listenAddrs) {
            if (listenAddr.empty()) {
                LOGV2_WARNING(23020, "Skipping empty bind address");
                continue;
            }

            const auto& swAddrs =
                resolver.resolve(HostAndPort(listenAddr, port), listenerOptions.enableIPv6);
            if (!swAddrs.isOK()) {
                LOGV2_WARNING(
                    23021, "Found no addresses for peer", "peer"_attr = swAddrs.getStatus());
                continue;
            }
            const auto& addrs = swAddrs.getValue();
            endpoints.insert(addrs.begin(), addrs.end());
        }
    }
    return endpoints;
}

AsioTransportLayer::ListenerInterface::ListenerInterface(std::mutex& sharedMutex,
                                                         std::shared_ptr<AsioReactor> reactor,
                                                         AsioTransportLayer* asioTransportLayer)
    : _sharedMutex(sharedMutex),
      _asioTransportLayer(asioTransportLayer),
      _establishmentReactor(std::make_shared<AsioReactor>()),
      _acceptorReactor(reactor) {};

AsioTransportLayer::ListenerInterface::~ListenerInterface() = default;

StatusWith<std::vector<std::unique_ptr<AsioTransportLayer::AcceptorRecord>>>
AsioTransportLayer::ListenerInterface::_createAcceptorRecords(
    const std::vector<int>& ports,
    const std::set<WrappedEndpoint>& endpoints,
    const Options& listenerOptions,
    bool isProxyUnixDomainSocket) {
    std::vector<std::unique_ptr<AcceptorRecord>> acceptorRecords;
    for (const auto& addr : endpoints) {
#ifndef _WIN32
        if (addr.family() == AF_UNIX) {
            if (::unlink(addr.toString().c_str()) == -1) {
                auto ec = lastPosixError();
                if (ec != posixError(ENOENT)) {
                    LOGV2_ERROR(23024,
                                "Failed to unlink socket file",
                                "path"_attr = addr.toString().c_str(),
                                "error"_attr = errorMessage(ec));
                    fassertFailedNoTrace(40486);
                }
            }
        }
#endif
        if (addr.family() == AF_INET6 && !listenerOptions.enableIPv6) {
            LOGV2_ERROR(23025, "Specified ipv6 bind address, but ipv6 is disabled");
            fassertFailedNoTrace(40488);
        }

        GenericAcceptor acceptor(*getReactor());
        try {
            acceptor.open(addr->protocol());
        } catch (std::exception&) {
            // Allow the server to start when "ipv6: true" and "bindIpAll: true", but the
            // platform does not support ipv6 (e.g., ipv6 kernel module is not loaded in
            // Linux).
            auto addrIsBindAll = [&] {
                for (auto port : ports) {
                    if (addr.toString() == fmt::format(":::{}", port)) {
                        return true;
                    }
                }
                return false;
            };

            if (errno == EAFNOSUPPORT && listenerOptions.enableIPv6 && addr.family() == AF_INET6 &&
                addrIsBindAll()) {
                LOGV2_WARNING(4206501,
                              "Failed to bind to {address} as the platform does not support ipv6",
                              "address"_attr = addr.toString());
                continue;
            }

            throw;
        }
        setSocketOption(
            acceptor, ReuseAddrOption(true), "acceptor reuse address", logv2::LogSeverity::Info());

        std::error_code ec;

        if (auto af = addr.family(); af == AF_INET || af == AF_INET6) {
            if (auto ec = tfo::initAcceptorSocket(acceptor))
                return errorCodeToStatus(ec, "setup tcpFastOpenIsConfigured");
        }
        if (addr.family() == AF_INET6) {
            setSocketOption(
                acceptor, IPV6OnlyOption(true), "acceptor v6 only", logv2::LogSeverity::Info());
        }

        (void)acceptor.non_blocking(true, ec);
        if (ec) {
            return errorCodeToStatus(ec, "setup non_blocking");
        }

        (void)acceptor.bind(*addr, ec);
        if (ec) {
            return errorCodeToStatus(ec, "setup bind").withContext(addr.toString());
        }

#ifndef _WIN32
        if (isProxyUnixDomainSocket) {
            setUnixDomainSocketPermissions(addr.toString(), kProxyUnixDomainSocketPerms);
            if (serverGlobalParams.proxySocketGid) {
                setUnixDomainSocketGroup(addr.toString(), *serverGlobalParams.proxySocketGid);
            }
        } else if (addr.family() == AF_UNIX) {
            setUnixDomainSocketPermissions(addr.toString(),
                                           serverGlobalParams.unixSocketPermissions);
        }
#endif
        auto endpoint = acceptor.local_endpoint(ec);
        if (ec) {
            return errorCodeToStatus(ec);
        }
        auto hostAndPort = endpointToHostAndPort(endpoint);

        auto record = std::make_unique<AcceptorRecord>(SockAddr(addr->data(), addr->size()),
                                                       std::move(acceptor));

        if (_listenerPort == 0 && (addr.family() == AF_INET || addr.family() == AF_INET6)) {
            record->address.setPort(hostAndPort.port());
            _listenerPort = hostAndPort.port();
        }
        // Expect a PROXY header on a proxy unix socket or on the load balancer port. The port check
        // matches how `CommonAsioSession` computes `isConnectedToLoadBalancerPort()`.
        const auto lbPort = _asioTransportLayer->loadBalancerPort();
        record->expectsProxyHeader =
            isProxyUnixDomainSocket || (lbPort && hostAndPort.port() == *lbPort);
        record->listener = this;
        acceptorRecords.push_back(std::move(record));
    }
    return std::move(acceptorRecords);
};

StatusWith<std::vector<std::unique_ptr<AsioTransportLayer::AcceptorRecord>>>
AsioTransportLayer::ListenerInterface::_retrieveAllAcceptorRecords(
    const std::vector<int>& ports,
    const std::vector<std::string>& listenIPAddrs,
    const std::vector<std::string>& listenUnixSocketsAddrs,
    const std::vector<std::string>& listenProxyUnixSocketsAddrs,
    const Options& listenerOptions) {
    WrappedResolver resolver(*getReactor());
    std::vector<std::unique_ptr<AcceptorRecord>> acceptorRecords;
    acceptorRecords.reserve(listenIPAddrs.size() + listenUnixSocketsAddrs.size() +
                            listenProxyUnixSocketsAddrs.size());
    auto addToRecords = [&](const std::vector<std::string>& addrs, bool isProxy) {
        // We process each vector of addresses separately and use the set<> below for deduplication
        std::set<WrappedEndpoint> endpoints = getEndpoints(ports, addrs, resolver, listenerOptions);
        auto resultAddrs = _createAcceptorRecords(ports, endpoints, listenerOptions, isProxy);
        if (!resultAddrs.isOK())
            return resultAddrs.getStatus();
        for (auto& p : resultAddrs.getValue())
            acceptorRecords.push_back(std::move(p));
        return Status::OK();
    };

    if (Status status = addToRecords(listenIPAddrs, false); !status.isOK())
        return status;
    if (Status status = addToRecords(listenUnixSocketsAddrs, false); !status.isOK())
        return status;
    if (Status status = addToRecords(listenProxyUnixSocketsAddrs, true); !status.isOK())
        return status;
    return acceptorRecords;
}

void AsioTransportLayer::ListenerInterface::stopListenerWithLock(std::unique_lock<std::mutex>& lk) {
    if (auto oldState = _listener.state; oldState != Listener::State::kShutdown) {
        _setListenerState(lk, Listener::State::kShuttingDown);
        _stopping.store(true);
        if (oldState == Listener::State::kActive) {
            lk.unlock();
            // Takes potentially a long time to finish draining and holds its own lock
            _endAndDrainEstablishingSessions(kSessionShutdownTimeout);
            lk.lock();
            while (_listener.state != Listener::State::kShutdown) {
                lk.unlock();
                _acceptorReactor->stop();
                lk.lock();
            }
        }
    }
}

AsioTransportLayer::ListenerInterface::AdmissionResult
AsioTransportLayer::ListenerInterface::tryAdmitSession(const std::shared_ptr<AsioSession>& session,
                                                       bool ignoreLimit) {
    const auto limit = gIngressEstablishmentMaxPendingConnections.loadRelaxed();
    std::lock_guard lk(_establishingMutex);
    if (_stopping.loadRelaxed()) {
        return AdmissionResult::kStopped;
    }
    if (!ignoreLimit && static_cast<int32_t>(_establishingSessions.size()) >= limit) {
        return AdmissionResult::kReject;
    }
    _establishingSessions.insert(session);
    _asioTransportLayer->_establishmentAdmitted.incrementRelaxed();
    return AdmissionResult::kAdmit;
}

bool AsioTransportLayer::ListenerInterface::untrackSession(
    const std::shared_ptr<AsioSession>& session) {
    std::lock_guard lk(_establishingMutex);
    const auto erased = _establishingSessions.erase(session);
    invariant(erased == 1);
    auto stopping = _stopping.loadRelaxed();
    if (stopping && _establishingSessions.empty()) {
        _establishingCv.notify_all();
    }
    return !stopping;
}

void AsioTransportLayer::ListenerInterface::recordEstablishment(
    boost::optional<Microseconds> establishedAfter) {
    if (establishedAfter) {
        _asioTransportLayer->_establishmentSucceeded.incrementRelaxed();
        _asioTransportLayer->_establishmentTimes.increment(*establishedAfter);
    } else {
        _asioTransportLayer->_establishmentFailed.incrementRelaxed();
    }
}

size_t AsioTransportLayer::ListenerInterface::numEstablishingSessions() const {
    std::lock_guard lk(_establishingMutex);
    return _establishingSessions.size();
}

void AsioTransportLayer::ListenerInterface::_endAndDrainEstablishingSessions(Milliseconds timeout) {
    std::vector<std::shared_ptr<AsioSession>> sessions;
    {
        std::lock_guard lk(_establishingMutex);
        sessions.assign(_establishingSessions.begin(), _establishingSessions.end());
    }

    // Pending reads must be explicitly canceled on Windows
    for (const auto& session : sessions) {
        session->end();
        session->cancelEstablishment();
    }

    std::unique_lock lk(_establishingMutex);
    if (!_establishingCv.wait_for(
            lk, timeout.toSystemDuration(), [&] { return _establishingSessions.empty(); })) {
        LOGV2_WARNING(13921802,
                      "Ingress connections were still establishing when the listener stopped",
                      "remaining"_attr = _establishingSessions.size());
    }
}

void AsioTransportLayer::ListenerInterface::_setListenerState(std::unique_lock<std::mutex>& lk,
                                                              Listener::State newState) {
    invariant(lk.owns_lock());
    _listener.state = newState;
    _listener.cv.notify_all();
}

void AsioTransportLayer::ListenerInterface::_runListener(std::string threadName,
                                                         int nEstablishmentThreads) {
    setThreadName(threadName);

    asioTransportLayerHangAtListenerStart.pauseWhileSet();
    std::unique_lock lk(_sharedMutex);
    std::vector<stdx::thread> establishmentWorkers;
    ON_BLOCK_EXIT([&] {
        if (lk.owns_lock()) {
            lk.unlock();
        }
        _establishmentReactor->stop();
        for (auto& worker : establishmentWorkers) {
            worker.join();
        }
        _establishmentReactor->drain();
        if (const auto remaining = numEstablishingSessions(); remaining != 0) {
            LOGV2_WARNING(13921806,
                          "Connections remain pending after draining the establishment reactor",
                          "listener"_attr = threadName,
                          "remaining"_attr = remaining);
        }
        lk.lock();
        _setListenerState(lk, Listener::State::kShutdown);
    });

    // If a priority port is configured, wait for the priority listener to become available before
    // starting the regular listener, so that it can redirect exempt connections to the priority
    // reactor immediately.
    if (auto* priority = _asioTransportLayer->_listenerInterfacePriorityPort.get();
        _asioTransportLayer->_seclEnabled && priority && this != priority) {
        priority->waitUntilListenerStarted(lk);
    }

    // Because multiple listener interfaces can be active at the same time (one thread per
    // interface), we must hold the lock when accessing the shared state in the following
    // operations.  Currently, listener threads run for _listenerInterfaceMainPort and
    // _listenerInterfacePriorityPort.
    if (_asioTransportLayer->_isShutdown.load() ||
        _listener.state == Listener::State::kShuttingDown) {
        LOGV2_DEBUG(9484000, 3, "Unable to start listening: transport layer in shutdown");
    } else {
        _startListening(lk);
        _setListenerState(lk, Listener::State::kActive);
        for (int i = 1; i <= nEstablishmentThreads; ++i) {
            establishmentWorkers.emplace_back([this, name = fmt::format("{}-{}", threadName, i)] {
                setThreadName(name);
                _establishmentReactor->run();
            });
        }
    }

    while (!_asioTransportLayer->_isShutdown.load() &&
           (_listener.state == Listener::State::kActive)) {
        lk.unlock();
        _acceptorReactor->run();
        lk.lock();
    }

    _stopAcceptors(lk);
}

void AsioTransportLayer::ListenerInterface::startListener(std::string threadName,
                                                          int nEstablishmentThreads) {
    invariant(nEstablishmentThreads >= 0);
    _listener.thread =
        stdx::thread([this, threadName = std::move(threadName), nEstablishmentThreads] {
            _runListener(threadName, nEstablishmentThreads);
        });
}

bool AsioTransportLayer::ListenerInterface::isListenerStarted() const {
    return _listener.thread.joinable();
}

void AsioTransportLayer::ListenerInterface::waitListenerThreadJoin() {
    _listener.thread.join();
}

void AsioTransportLayer::ListenerInterface::waitUntilListenerStarted(
    std::unique_lock<std::mutex>& lk) {
    _listener.cv.wait(lk, [this] { return _listener.state != Listener::State::kNew; });
}


std::shared_ptr<AsioReactor> AsioTransportLayer::ListenerInterface::getReactor() const {
    return _acceptorReactor;
}

std::shared_ptr<AsioReactor> AsioTransportLayer::ListenerInterface::getEstablishmentReactor()
    const {
    return _establishmentReactor;
}

AsioTransportLayer::Listener::State AsioTransportLayer::ListenerInterface::getListenerState()
    const {
    return _listener.state;
}

void AsioTransportLayer::ListenerInterface::_startListening(WithLock lk) {
    const int listenBacklog = serverGlobalParams.listenBacklog
        ? *serverGlobalParams.listenBacklog
        : ProcessInfo::getDefaultListenBacklog();
    for (auto& acceptorRecord : _acceptorRecords) {
        asio::error_code ec;
        (void)acceptorRecord->acceptor.listen(listenBacklog, ec);
        if (ec) {
            LOGV2_FATAL(31339,
                        "Error listening for new connections on listen address",
                        "listenAddrs"_attr = acceptorRecord->address,
                        "error"_attr = ec.message());
        }
        _asioTransportLayer->_acceptConnection(*acceptorRecord);
        LOGV2(23015, "Listening on", "address"_attr = acceptorRecord->address);
    }

    const char* ssl = "off";
#ifdef MONGO_CONFIG_SSL
    if (_asioTransportLayer->sslMode() != SSLParams::SSLMode_disabled) {
        ssl = "on";
    }
#endif
    LOGV2(23016, "Waiting for connections", "port"_attr = _listenerPort, "ssl"_attr = ssl);
}

void AsioTransportLayer::ListenerInterface::_stopAcceptors(WithLock lk) {
    // Loop through the acceptors and cancel their calls to async_accept. This will prevent new
    // connections from being opened.
    for (auto& acceptorRecord : _acceptorRecords) {
        acceptorRecord->acceptor.cancel();
        auto& addr = acceptorRecord->address;
        if (addr.getType() == AF_UNIX && !addr.isAnonymousUNIXSocket()) {
            auto path = addr.getAddr();
            LOGV2(23017, "removing socket file", "path"_attr = path);
            if (::unlink(path.c_str()) != 0) {
                auto ec = lastPosixError();
                LOGV2_WARNING(23022,
                              "Unable to remove UNIX socket",
                              "path"_attr = path,
                              "error"_attr = errorMessage(ec));
            }
        }
    }
}

void AsioTransportLayer::ListenerInterface::setAcceptorRecords(
    std::vector<std::unique_ptr<AcceptorRecord>>&& records) {
    _acceptorRecords = std::move(records);
}

const std::vector<std::unique_ptr<AsioTransportLayer::AcceptorRecord>>&
AsioTransportLayer::ListenerInterface::getAcceptorRecords() {
    return _acceptorRecords;
}

Status makeConnectError(Status status, const HostAndPort& peer, const WrappedEndpoint& endpoint) {
    std::string errmsg;
    if (peer.toString() != endpoint.toString() && !endpoint.toString().empty()) {
        errmsg = str::stream() << "Error connecting to " << peer << " (" << endpoint.toString()
                               << ")";
    } else {
        errmsg = str::stream() << "Error connecting to " << peer;
    }

    return status.withContext(errmsg);
}


StatusWith<std::shared_ptr<Session>> AsioTransportLayer::connect(
    HostAndPort peer,
    ConnectSSLMode sslMode,
    Milliseconds timeout,
    const boost::optional<TransientSSLParams>& transientSSLParams) {
    if (transientSSLParams) {
        uassert(ErrorCodes::InvalidSSLConfiguration,
                "Specified transient SSL params but connection SSL mode is not set",
                sslMode == kEnableSSL);
        LOGV2_DEBUG(5270701,
                    2,
                    "Synchronously connecting to peer using transient SSL connection",
                    "peer"_attr = peer);
    } else {
        LOGV2_DEBUG(9484006, 3, "Synchronously connecting to peer", "peer"_attr = peer);
    }

    WrappedResolver resolver(*_egressReactor);
    globalNetworkCounter().incrementEgressResolutionOperations();
    Date_t timeBefore = Date_t::now();
    auto swEndpoints = resolver.resolve(peer, _listenerOptions.enableIPv6);
    Milliseconds dnsResolveLatency = Date_t::now() - timeBefore;
    _dnsResolveStatsMillis.record(durationCount<Milliseconds>(dnsResolveLatency));
    if (dnsResolveLatency > kSlowOperationThreshold) {
        globalNetworkCounter().incrementNumSlowDNSOperations();
    }

    if (!swEndpoints.isOK()) {
        return swEndpoints.getStatus();
    }

    auto endpoints = std::move(swEndpoints.getValue());
    auto sws = _doSyncConnect(endpoints.front(), peer, timeout, transientSSLParams);
    if (!sws.isOK()) {
        return sws.getStatus();
    }

    LOGV2_DEBUG(9484008,
                3,
                "Sync connection established with peer",
                "peer"_attr = peer,
                "sessionId"_attr = sws.getValue()->id());

    auto session = std::move(sws.getValue());
    session->ensureSync();

#ifndef _WIN32
    if (endpoints.front().family() == AF_UNIX) {
        return static_cast<std::shared_ptr<Session>>(std::move(session));
    }
#endif

#ifndef MONGO_CONFIG_SSL
    if (sslMode == kEnableSSL) {
        return {ErrorCodes::InvalidSSLConfiguration, "SSL requested but not supported"};
    }
#else
    auto globalSSLMode = this->sslMode();
    if (sslMode == kEnableSSL ||
        (sslMode == kGlobalSSLMode &&
         ((globalSSLMode == SSLParams::SSLMode_preferSSL) ||
          (globalSSLMode == SSLParams::SSLMode_requireSSL)))) {

        if (auto sslStatus = session->buildSSLSocket(peer); !sslStatus.isOK()) {
            return sslStatus;
        }

        // The handshake is complete once either of the following passes the finish line:
        // - The thread running the handshake returns from `handshakeSSLForEgress`.
        // - The thread running `TimerService` cancels the handshake due to a timeout.
        auto finishLine = std::make_shared<StrongWeakFinishLine>(2);

        // Schedules a task to cancel the synchronous handshake if it does not complete before the
        // specified timeout.
        auto timer = _timerService->makeTimer();

#ifndef _WIN32
        // TODO SERVER-62035: enable the following on Windows.
        if (timeout > Milliseconds(0)) {
            timer->waitUntil(_timerService->now() + timeout)
                .getAsync([finishLine, session, timeout](Status status) {
                    if (status.isOK() && finishLine->arriveStrongly()) {
                        LOGV2(8524900, "Handshake timeout threshold hit", "timeout"_attr = timeout);
                        session->end();
                    }
                });
        }
#endif

        globalNetworkCounter().incrementEgressSSLOperations();
        Date_t timeBefore = Date_t::now();
        auto sslStatus = session->handshakeSSLForEgress(peer).getNoThrow();
        Date_t timeAfter = Date_t::now();

        if (timeAfter - timeBefore > kSlowOperationThreshold) {
            globalNetworkCounter().incrementNumSlowSSLOperations();
        }

        if (finishLine->arriveStrongly()) {
            LOGV2_DEBUG(9484009,
                        3,
                        "Sync TLS handshake completed with peer",
                        "peer"_attr = peer,
                        "sessionId"_attr = session->id(),
                        "duration"_attr = timeAfter - timeBefore);
            timer->cancel();
        } else if (!sslStatus.isOK()) {
            // We only take this path if the handshake times out. Overwrite the socket exception
            // with a network timeout.
            auto errMsg = fmt::format("SSL handshake timed out after {}",
                                      (timeAfter - timeBefore).toString());
            sslStatus = Status(ErrorCodes::NetworkTimeout, errMsg);
            LOGV2(5490001,
                  "Timed out while running handshake",
                  "peer"_attr = peer,
                  "timeout"_attr = timeout);
        }

        if (!sslStatus.isOK()) {
            return sslStatus;
        }
    }
#endif

    return static_cast<std::shared_ptr<Session>>(std::move(session));
}

template <typename Endpoint>
StatusWith<std::shared_ptr<AsioSession>> AsioTransportLayer::_doSyncConnect(
    Endpoint endpoint,
    const HostAndPort& peer,
    const Milliseconds& timeout,
    boost::optional<TransientSSLParams> transientSSLParams) {
    AsioSession::GenericSocket sock(*_egressReactor);
    std::error_code ec;

    const auto protocol = endpoint->protocol();
    sock.open(protocol);

    if (auto af = protocol.family(); af == AF_INET || af == AF_INET6) {
        if (auto ec = tfo::initOutgoingSocket(sock)) {
            return errorCodeToStatus(ec, "syncConnect tcpFastOpenIsConfigured");
        }
    }

    sock.non_blocking(true);

    auto now = Date_t::now();
    auto expiration = now + timeout;
    do {
        auto curTimeout = expiration - now;
        sock.connect(*endpoint, curTimeout.toSystemDuration(), ec);
        if (ec) {
            now = Date_t::now();
        }
        // We loop below if ec == interrupted to deal with EINTR failures, otherwise we handle
        // the error/timeout below.
    } while (ec == asio::error::interrupted && now < expiration);

    auto status = [&] {
        if (ec) {
            return errorCodeToStatus(ec, "syncConnect connect error");
        } else if (now >= expiration) {
            return Status(ErrorCodes::NetworkTimeout, "Timed out");
        } else {
            return Status::OK();
        }
    }();

    if (!status.isOK()) {
        return makeConnectError(status, peer, endpoint);
    }

    sock.non_blocking(false);
    try {
        std::shared_ptr<const transport::SSLConnectionContext> transientSSLContext;
#ifdef MONGO_CONFIG_SSL
        if (transientSSLParams) {
            auto statusOrContext = createTransientSSLContext(transientSSLParams.value());
            uassertStatusOK(statusOrContext.getStatus());
            transientSSLContext = std::move(statusOrContext.getValue());
        }
#endif
        return std::make_shared<SyncAsioSession>(
            this, std::move(sock), false, *endpoint, transientSSLContext);
    } catch (const asio::system_error& e) {
        return errorCodeToStatus(e.code(), "syncConnect AsioSession constructor");
    } catch (const DBException& e) {
        return e.toStatus();
    }
}

Future<std::shared_ptr<Session>> AsioTransportLayer::asyncConnect(
    HostAndPort peer,
    ConnectSSLMode sslMode,
    const ReactorHandle& reactor,
    Milliseconds timeout,
    std::shared_ptr<ConnectionMetrics> connectionMetrics,
    std::shared_ptr<const SSLConnectionContext> transientSSLContext) {
    invariant(connectionMetrics);
    connectionMetrics->onConnectionStarted();

    if (transientSSLContext) {
        uassert(ErrorCodes::InvalidSSLConfiguration,
                "Specified transient SSL context but connection SSL mode is not set",
                sslMode == kEnableSSL);
        LOGV2_DEBUG(5270601,
                    2,
                    "Asynchronously connecting to peer using transient SSL connection",
                    "peer"_attr = peer);
    } else {
        LOGV2_DEBUG(9484007, 3, "Asynchronously connecting to peer", "peer"_attr = peer);
    }

    struct AsyncConnectState {
        AsyncConnectState(HostAndPort peer,
                          asio::io_context& context,
                          Promise<std::shared_ptr<Session>> promise_,
                          const ReactorHandle& reactor)
            : promise(std::move(promise_)),
              socket(context),
              timeoutTimer(context),
              resolver(context),
              peer(std::move(peer)),
              reactor(reactor) {}

        Atomic<bool> done{false};
        Promise<std::shared_ptr<Session>> promise;

        std::mutex mutex;
        AsioSession::GenericSocket socket;
        AsioReactorTimer timeoutTimer;
        WrappedResolver resolver;
        WrappedEndpoint resolvedEndpoint;
        const HostAndPort peer;
        std::shared_ptr<AsioSession> session;
        ReactorHandle reactor;
    };

    auto reactorImpl = checked_cast<AsioReactor*>(reactor.get());
    auto pf = makePromiseFuture<std::shared_ptr<Session>>();
    auto connector = std::make_shared<AsyncConnectState>(
        std::move(peer), *reactorImpl, std::move(pf.promise), reactor);
    Future<std::shared_ptr<Session>> mergedFuture = std::move(pf.future);

    if (connector->peer.host().empty()) {
        return Status{ErrorCodes::HostNotFound, "Hostname or IP address to connect to is empty"};
    }

    if (timeout > Milliseconds{0} && timeout < Milliseconds::max()) {
        connector->timeoutTimer.waitUntil(reactor->now() + timeout)
            .getAsync([connector](Status status) {
                if (status == ErrorCodes::CallbackCanceled || connector->done.swap(true)) {
                    return;
                }

                connector->promise.setError(
                    makeConnectError({ErrorCodes::NetworkTimeout, "Connecting timed out"},
                                     connector->peer,
                                     connector->resolvedEndpoint));

                std::error_code ec;
                std::lock_guard<std::mutex> lk(connector->mutex);
                connector->resolver.cancel();
                if (connector->session) {
                    connector->session->end();
                } else {
                    (void)connector->socket.cancel(ec);
                }
            });
    }

    Date_t timeBefore = Date_t::now();

    auto resolverFuture = [&]() {
        if (auto sfp = asioTransportLayerDelayConnection.scoped(); MONGO_unlikely(sfp.isActive())) {
            Milliseconds delay{sfp.getData()["millis"].safeNumberInt()};
            Date_t deadline = reactor->now() + delay;
            if ((delay > Milliseconds(0)) && (deadline < Date_t::max())) {
                LOGV2(6885900,
                      "delayConnection fail point is active, delaying connection establishment",
                      "delay"_attr = delay);

                // Normally, the unique_ptr returned by makeTimer() is stored somewhere where we can
                // ensure its validity. Here, we have to make it a shared_ptr and capture it so it
                // remains valid until the timer fires.
                std::shared_ptr<ReactorTimer> delayTimer = reactor->makeTimer();
                return delayTimer->waitUntil(deadline).then(
                    [delayTimer, connector, enableIPv6 = _listenerOptions.enableIPv6] {
                        LOGV2(6885901, "finished delaying the connection");
                        globalNetworkCounter().incrementEgressResolutionOperations();
                        return connector->resolver.asyncResolve(connector->peer, enableIPv6);
                    });
            }
        }
        globalNetworkCounter().incrementEgressResolutionOperations();
        return connector->resolver.asyncResolve(connector->peer, _listenerOptions.enableIPv6);
    }();

    std::move(resolverFuture)
        .then([connector, timeBefore, connectionMetrics, this](
                  WrappedResolver::EndpointVector results) {
            try {
                connectionMetrics->onDNSResolved();

                Milliseconds resolveLatency = Date_t::now() - timeBefore;
                _dnsResolveStatsMillis.record(durationCount<Milliseconds>(resolveLatency));
                if (resolveLatency > kSlowOperationThreshold) {
                    LOGV2_WARNING(23019,
                                  "DNS resolution while connecting to peer was slow",
                                  "peer"_attr = connector->peer,
                                  "duration"_attr = resolveLatency);
                    globalNetworkCounter().incrementNumSlowDNSOperations();
                }

                std::lock_guard<std::mutex> lk(connector->mutex);

                connector->resolvedEndpoint = results.front();
                connector->socket.open(connector->resolvedEndpoint->protocol());
                connector->socket.non_blocking(true);
            } catch (asio::system_error& ex) {
                return futurize(ex.code());
            }

            if (auto ec = tfo::initOutgoingSocket(connector->socket)) {
                return futurize(ec);
            }
            return connector->socket.async_connect(*connector->resolvedEndpoint, UseFuture{});
        })
        .then([this, connector, sslMode, transientSSLContext, connectionMetrics]() -> Future<void> {
            connectionMetrics->onTCPConnectionEstablished();

            std::unique_lock<std::mutex> lk(connector->mutex);
            connector->session = [&] {
                try {
                    return std::make_shared<AsyncAsioSession>(this,
                                                              std::move(connector->socket),
                                                              false,
                                                              *connector->resolvedEndpoint,
                                                              transientSSLContext);
                } catch (const asio::system_error& e) {
                    iasserted(errorCodeToStatus(e.code(), "asyncConnect AsioSession constructor"));
                }
            }();
            connector->session->ensureAsync();

            LOGV2_DEBUG(9484010,
                        3,
                        "Async connection established with peer",
                        "peer"_attr = connector->peer,
                        "sessionId"_attr = connector->session->id());

#ifndef MONGO_CONFIG_SSL
            if (sslMode == kEnableSSL) {
                uasserted(ErrorCodes::InvalidSSLConfiguration, "SSL requested but not supported");
            }
#else
            auto globalSSLMode = this->sslMode();
            if (sslMode == kEnableSSL ||
                (sslMode == kGlobalSSLMode &&
                 ((globalSSLMode == SSLParams::SSLMode_preferSSL) ||
                  (globalSSLMode == SSLParams::SSLMode_requireSSL)))) {
                if (const auto sslStatus = connector->session->buildSSLSocket(connector->peer);
                    !sslStatus.isOK()) {
                    return sslStatus;
                }
                globalNetworkCounter().incrementEgressSSLOperations();
                Date_t timeBefore = Date_t::now();
                return connector->session->handshakeSSLForEgress(connector->peer)
                    .then([connector, timeBefore, connectionMetrics] {
                        const auto duration = Date_t::now() - timeBefore;
                        LOGV2_DEBUG(9484012,
                                    3,
                                    "Async TLS handshake completed with peer",
                                    "peer"_attr = connector->peer,
                                    "sessionId"_attr = connector->session->id(),
                                    "duration"_attr = duration);
                        connectionMetrics->onTLSHandshakeFinished();

                        if (duration > kSlowOperationThreshold) {
                            globalNetworkCounter().incrementNumSlowSSLOperations();
                        }
                        return Status::OK();
                    });
            }
#endif
            return Status::OK();
        })
        .onError([connector](Status status) -> Future<void> {
            return makeConnectError(status, connector->peer, connector->resolvedEndpoint);
        })
        .getAsync([connector](Status connectResult) {
            if (MONGO_unlikely(asioTransportLayerAsyncConnectTimesOut.shouldFail())) {
                LOGV2(23013, "asyncConnectTimesOut fail point is active. simulating timeout.");
                return;
            }

            if (connector->done.swap(true)) {
                return;
            }

            connector->timeoutTimer.cancel();
            if (connectResult.isOK()) {
                connector->promise.emplaceValue(std::move(connector->session));
            } else {
                connector->promise.setError(connectResult);
            }
        });

    return mergedFuture;
}

Status AsioTransportLayer::ListenerInterface::setup(
    const std::vector<int>& ports,
    const std::vector<std::string>& listenIPAddrs,
    const std::vector<std::string>& listenUnixSocketsAddrs,
    const std::vector<std::string>& listenProxyUnixSocketsAddrs,
    Options& listenerOptions) {

    if (auto foStatus = tfo::ensureInitialized(); !foStatus.isOK()) {
        return foStatus;
    }

    if (!listenerOptions.isIngress() &&
        (!listenIPAddrs.empty() || !listenUnixSocketsAddrs.empty())) {
        return {ErrorCodes::BadValue,
                "Cannot bind to listening sockets with ingress networking is disabled"};
    }

    auto result = _retrieveAllAcceptorRecords(
        ports, listenIPAddrs, listenUnixSocketsAddrs, listenProxyUnixSocketsAddrs, listenerOptions);
    if (!result.isOK()) {
        return result.getStatus();
    }
    setAcceptorRecords(std::move(result.getValue()));

    if ((getAcceptorRecords()).empty() && listenerOptions.isIngress()) {
        return Status(ErrorCodes::SocketException, "No available addresses/ports to bind to");
    }

    return Status::OK();
}

Status AsioTransportLayer::setup() {
    // Since the load balancer port value is set to zero to disable the port entirely and the
    // priority port cannot be zero (range of possible value starting from 1), the main port is
    // the only port which could be specified as ephemeral.
    if (_listenerOptions.port == 0 && _listenerOptions.ipList.size() > 1) {
        return Status(ErrorCodes::BadValue,
                      "Port 0 (ephemeral port) is not allowed when"
                      " listening on multiple IP interfaces");
    }

    auto getlistenIPAddrs = [&]() {
        std::vector<std::string> listenAddrs;
        if (_listenerOptions.ipList.empty() && _listenerOptions.isIngress()) {
            listenAddrs = {"127.0.0.1"};
            if (_listenerOptions.enableIPv6) {
                listenAddrs.emplace_back("::1");
            }
        } else if (!_listenerOptions.ipList.empty()) {
            listenAddrs = _listenerOptions.ipList;
        }
        return listenAddrs;
    };

    auto getUnixDomainSocketAddrs = [&](const std::vector<int>& ports) -> std::vector<std::string> {
#ifndef _WIN32
        std::vector<std::string> listenAddrs;
        if (_listenerOptions.useUnixSockets && _listenerOptions.isIngress()) {
            for (const auto port : ports) {
                listenAddrs.push_back(makeUnixSockPath(port));
            }
        }
        return listenAddrs;
#else
        return {};
#endif
    };


    auto getProxyUnixDomainSocketAddrs = [&](const std::vector<int>& ports) {
        std::vector<std::string> listenAddrs;
#ifndef _WIN32
        if (!_listenerOptions.unixProxySocketPrefix.empty() && _listenerOptions.isIngress()) {
            listenAddrs.reserve(ports.size());
            for (auto port : ports) {
                auto path = makeProxyUnixSockPath(port, _listenerOptions.unixProxySocketPrefix);
                listenAddrs.emplace_back(path);
                _proxyUnixSocketAddrs.insert(path);
            }
        }
#endif
        return listenAddrs;
    };

    const auto listenIPAddrs = getlistenIPAddrs();

    std::vector<int> ports = {_listenerOptions.port};
    if (_listenerOptions.loadBalancerPort) {
        ports.push_back(*_listenerOptions.loadBalancerPort);
    }
    const auto listenUnixDomainSocketAddrs = getUnixDomainSocketAddrs(ports);
    const auto listenProxyUnixDomainSocketAddrs{
        getProxyUnixDomainSocketAddrs({_listenerOptions.port})};
    if (_listenerOptions.secondaryPort) {
        ports.push_back(*_listenerOptions.secondaryPort);
    }
    if (auto status = _listenerInterfaceMainPort->setup(ports,
                                                        listenIPAddrs,
                                                        listenUnixDomainSocketAddrs,
                                                        listenProxyUnixDomainSocketAddrs,
                                                        _listenerOptions);
        !status.isOK())
        return status;
    if (_listenerInterfacePriorityPort) {
        std::vector<int> ports = {*_listenerOptions.priorityPort};
        const auto listenUnixDomainSocketAddrs = getUnixDomainSocketAddrs(ports);
        const auto listenProxyUnixDomainSocketAddrs{getProxyUnixDomainSocketAddrs(ports)};
        auto status = _listenerInterfacePriorityPort->setup(ports,
                                                            listenIPAddrs,
                                                            listenUnixDomainSocketAddrs,
                                                            listenProxyUnixDomainSocketAddrs,
                                                            _listenerOptions);
        if (!status.isOK()) {
            return status;
        }
    }

#ifdef MONGO_CONFIG_SSL
    std::shared_ptr<SSLManagerInterface> manager = nullptr;
    if (SSLManagerCoordinator::get()) {
        manager = SSLManagerCoordinator::get()->getSSLManager();
    }
    return rotateCertificates(manager, true);
#endif

    return Status::OK();
}

std::vector<std::pair<SockAddr, int>> AsioTransportLayer::getListenerSocketBacklogQueueDepths()
    const {
    std::vector<std::pair<SockAddr, int>> queueDepths;
    for (auto&& record : _listenerInterfaceMainPort->getAcceptorRecords()) {
        queueDepths.push_back({SockAddr(record->address), record->backlogQueueDepth.load()});
    }
    if (_listenerInterfacePriorityPort) {
        for (auto&& record : _listenerInterfacePriorityPort->getAcceptorRecords()) {
            queueDepths.push_back({SockAddr(record->address), record->backlogQueueDepth.load()});
        }
    }
    return queueDepths;
}

void AsioTransportLayer::appendStatsForServerStatus(BSONObjBuilder* bob) const {
    // We turn listenerProcessingTime into a bson here to preserve the prior format where the type
    // was "Milliseconds"
    bob->append("listenerProcessingTime",
                BSON("durationMicros" << _listenerProcessingTotalMicros.load()));
    static const auto bucketKeys = makeHistogramBucketKeys(_listenerProcessingTimes);
    appendHistogram(*bob, _listenerProcessingTimes, "listenerProcessingTimeHistogram", bucketKeys);
    BSONArrayBuilder queueDepthsArrayBuilder(
        bob->subarrayStart("listenerSocketBacklogQueueDepths"));
    for (const auto& record : _listenerInterfaceMainPort->getAcceptorRecords()) {
        BSONObjBuilder{queueDepthsArrayBuilder.subobjStart()}.append(
            record->address.toString(), record->backlogQueueDepth.load());
    }
    if (_listenerInterfacePriorityPort) {
        for (const auto& record : _listenerInterfacePriorityPort->getAcceptorRecords()) {
            BSONObjBuilder{queueDepthsArrayBuilder.subobjStart()}.append(
                record->address.toString(), record->backlogQueueDepth.load());
        }
    }
    queueDepthsArrayBuilder.done();
    bob->append("connsDiscardedDueToClientDisconnect", _discardedDueToClientDisconnect.get());
    bob->append("connsRejectedDueToMaxPendingProxyProtocolHeader",
                _discardedDueToMaximumPendingOnProxyHeader.get());
    if (_seclEnabled) {
        bob->append("connsRejectedDueToMaxPendingEstablishment",
                    _discardedDueToMaxPendingEstablishment.get());
        bob->append("connsEstablishmentExempted", _establishmentExempted.get());
        bob->append("connsEstablishmentAdmitted", _establishmentAdmitted.get());
        bob->append("connsEstablishmentSucceeded", _establishmentSucceeded.get());
        bob->append("connsEstablishmentFailed", _establishmentFailed.get());
        static const auto establishmentBucketKeys = makeHistogramBucketKeys(_establishmentTimes);
        appendHistogram(
            *bob, _establishmentTimes, "establishmentTimeHistogram", establishmentBucketKeys);
        auto establishing = _listenerInterfaceMainPort->numEstablishingSessions();
        if (_listenerInterfacePriorityPort) {
            establishing += _listenerInterfacePriorityPort->numEstablishingSessions();
        }
        bob->append("connsPendingEstablishment", static_cast<long long>(establishing));
    }
    BSONObjBuilder dnsStatsBuilder(bob->subobjStart("dnsResolveStatsLastMin"));
    RollingStatsResult dnsResolveStatsMillis = _dnsResolveStatsMillis.getStats();
    dnsStatsBuilder.append("count", dnsResolveStatsMillis.count);
    dnsStatsBuilder.append("meanMillis", dnsResolveStatsMillis.mean);
    dnsStatsBuilder.append("maxMillis", dnsResolveStatsMillis.max);
    dnsStatsBuilder.append("p50Millis", dnsResolveStatsMillis.p50);
    dnsStatsBuilder.append("p90Millis", dnsResolveStatsMillis.p90);
    dnsStatsBuilder.append("p99Millis", dnsResolveStatsMillis.p99);
    dnsStatsBuilder.done();
}

void AsioTransportLayer::appendStatsForFTDC(BSONObjBuilder& bob) const {
    bob.append("numSelfConnections", _numNonUDSSelfConnections.get());
}

Status AsioTransportLayer::start() {
    std::unique_lock lk(_mutex);
    if (_isShutdown.load()) {
        LOGV2(6986801, "Cannot start an already shutdown TransportLayer");
        return ShutdownStatus;
    }

    if (_listenerOptions.isIngress()) {
        // Only start the listener threads if the TL wasn't shut down before start() was invoked.
        if (_listenerInterfaceMainPort->getListenerState() == Listener::State::kNew &&
            (!_listenerInterfacePriorityPort ||
             _listenerInterfacePriorityPort->getListenerState() == Listener::State::kNew)) {
            invariant(_sessionManager);
            const auto threadCount = [&](int configured) {
                if (!_seclEnabled) {
                    return 0;
                }
                return configured > 0
                    ? configured
                    : std::max(1, static_cast<int>(ProcessInfo::getNumAvailableCores()));
            };
            _listenerInterfaceMainPort->startListener("listener",
                                                      threadCount(gIngressEstablishmentThreads));
            if (_listenerInterfacePriorityPort) {
                _listenerInterfacePriorityPort->startListener(
                    "listenerForPriority", threadCount(gIngressEstablishmentPriorityThreads));
            }
            _listenerInterfaceMainPort->waitUntilListenerStarted(lk);
            if (_listenerInterfacePriorityPort) {
                _listenerInterfacePriorityPort->waitUntilListenerStarted(lk);
            }
        }
    } else {
        invariant(_listenerInterfaceMainPort->getAcceptorRecords().empty());
        if (_listenerInterfacePriorityPort) {
            invariant(_listenerInterfacePriorityPort->getAcceptorRecords().empty());
        }
    }

    return Status::OK();
}

void AsioTransportLayer::shutdown() {
    std::unique_lock lk(_mutex);

    if (_isShutdown.swap(true)) {
        // We were already stopped
        return;
    }

    stopAcceptingSessionsWithLock(std::move(lk));

    _timerService->stop();

    _tlsHandshakePool->shutdown();
    _tlsHandshakePool->join();

    if (_sessionManager) {
        LOGV2(4784923, "Shutting down the ASIO transport SessionManager");
        if (!_sessionManager->shutdown(kSessionShutdownTimeout)) {
            LOGV2(20563, "SessionManager did not shutdown within the time limit");
        }
    }
}

void AsioTransportLayer::stopAcceptingSessionsWithLock(std::unique_lock<std::mutex> lk) {
    if (!_listenerOptions.isIngress()) {
        // Egress only reactors never start a listener
        return;
    }

    _listenerInterfaceMainPort->stopListenerWithLock(lk);
    if (_listenerInterfacePriorityPort) {
        _listenerInterfacePriorityPort->stopListenerWithLock(lk);
    }

    if (!_listenerInterfaceMainPort->isListenerStarted() &&
        (!_listenerInterfacePriorityPort || !_listenerInterfacePriorityPort->isListenerStarted())) {
        // If the listeners never started, then we can return now
        return;
    }

    // Release the lock and wait for the threads to die
    lk.unlock();
    _listenerInterfaceMainPort->waitListenerThreadJoin();
    if (_listenerInterfacePriorityPort && _listenerInterfacePriorityPort->isListenerStarted()) {
        _listenerInterfacePriorityPort->waitListenerThreadJoin();
    }
}

void AsioTransportLayer::stopAcceptingSessions() {
    stopAcceptingSessionsWithLock(std::unique_lock(_mutex));
}

ExecutorPtr AsioTransportLayer::tlsHandshakePool() const {
    return _tlsHandshakePool;
}

ReactorHandle AsioTransportLayer::getReactor(WhichReactor which) {
    switch (which) {
        case TransportLayer::kIngress:
            return _ingressReactor;
        case TransportLayer::kEgress:
            return _egressReactor;
        case TransportLayer::kNewReactor:
            return makeReactor(ReactorOptions{});
    }

    MONGO_UNREACHABLE;
}

ReactorHandle AsioTransportLayer::makeReactor(ReactorOptions options) {
    return std::make_shared<AsioReactor>(std::move(options));
}

namespace {
bool isConnectionResetError(const std::error_code& ec) {
    // Connection reset errors classically present as asio::error::eof, but can bubble up as
    // asio::error::invalid_argument when calling into socket.set_option().
    return ec == asio::error::eof || ec == asio::error::invalid_argument;
}

void logAcceptError(const DBException& e) {
    LOGV2_WARNING(23023, "Error accepting new connection", "error"_attr = e);
}

/** Tricky: TCP can be represented by IPPROTO_IP or IPPROTO_TCP. */
template <typename Protocol>
bool isTcp(Protocol&& p) {
    auto pf = p.family();
    auto pt = p.type();
    auto pp = p.protocol();
    return (pf == AF_INET || pf == AF_INET6) && (pt == SOCK_STREAM) &&
        (pp == IPPROTO_IP || pp == IPPROTO_TCP);
}
}  // namespace

std::unique_ptr<AsioTransportLayer::TokenType>
AsioTransportLayer::_makeParseProxyTokenIfPossible() {
    std::lock_guard lk(_mutex);
    if (_numConnectionsPendingProxyHeader >= gProxyProtocolMaximumPendingConnections.load()) {
        return {};
    }
    ++_numConnectionsPendingProxyHeader;
    return std::make_unique<TokenType>([this] {
        std::lock_guard lk(_mutex);
        --_numConnectionsPendingProxyHeader;
    });
}

void AsioTransportLayer::_acceptConnection(AcceptorRecord& record) {
    asioTransportLayerHangBeforeAcceptCallback.pauseWhileSet();
    auto& acceptor = record.acceptor;
    _trySetListenerSocketBacklogQueueDepth(acceptor);
    auto onAccept = [this, &record, &acceptor](const std::error_code& ec,
                                               AsioSession::GenericSocket peerSocket) mutable {
        Timer timer;
        asioTransportLayerHangDuringAcceptCallback.pauseWhileSet();

        if (_isShutdown.load() || (_seclEnabled && record.listener->isStopping())) {
            LOGV2_DEBUG(9484001, 3, "Unable to accept connection: transport layer in shutdown");
            return;
        }

        if (ec) {
            LOGV2(23018,
                  "Error accepting new connection on local endpoint",
                  "localEndpoint"_attr = endpointToHostAndPort(acceptor.local_endpoint()),
                  "error"_attr = ec.message());
            _acceptConnection(record);
            return;
        }

        if (MONGO_unlikely(shouldDiscardSocketDueToLostConnectivity(peerSocket))) {
            _discardedDueToClientDisconnect.incrementRelaxed();
            _acceptConnection(record);
            return;
        }

#ifdef TCPI_OPT_SYN_DATA
        try {
            TcpInfoOption tcpi{};
            peerSocket.get_option(tcpi);
            if (tcpi->tcpi_options & TCPI_OPT_SYN_DATA)
                globalNetworkCounter().acceptedTFOIngress();
        } catch (const asio::system_error&) {
        }
#endif

        ScopeGuard nextAcceptGuarantee([&]() {
            const Microseconds processingTime{timer.micros()};
            _listenerProcessingTotalMicros.fetchAndAddRelaxed(processingTime.count());
            _listenerProcessingTimes.increment(processingTime);
            _acceptConnection(record);
        });

        try {
            std::shared_ptr<AsioSession> session =
                std::make_shared<SyncAsioSession>(this, std::move(peerSocket), true);
            // Do not count UDS connections towards the number of self connections
            if ((session->remote().isLocalHost() ||
                 session->local().host() == session->remote().host()) &&
                !isUnixDomainSocket(session->remote().host())) {
                _numNonUDSSelfConnections.increment();
            }
            const bool expectsProxyHeader =
                session->isConnectedToLoadBalancerPort() || session->isConnectedToProxyUnixSocket();
            tassert(13929400,
                    "Acceptor and session disagree about whether to expect a PROXY header",
                    !_seclEnabled || expectsProxyHeader == record.expectsProxyHeader);

            if (expectsProxyHeader) {
                if (session->isConnectedToProxyUnixSocket()) {
                    Status status = session->validateProxyUnixSocketPeerPermissions();
                    if (status.code() == ErrorCodes::Unauthorized) {
                        static logv2::SeveritySuppressor suppressor{Seconds(10),
                                                                    logv2::LogSeverity::Warning(),
                                                                    logv2::LogSeverity::Debug(2)};
                        LOGV2_DEBUG(11793400,
                                    suppressor().toInt(),
                                    "Unauthorized proxy unix domain socket peer credential",
                                    "error"_attr = status);
                        return;
                    }
                    if (!status.isOK()) {
                        static logv2::SeveritySuppressor suppressor{
                            Seconds(10), logv2::LogSeverity::Error(), logv2::LogSeverity::Debug(2)};
                        LOGV2_DEBUG(11793401,
                                    suppressor().toInt(),
                                    "Proxy unix domain socket peer credential check failure",
                                    "error"_attr = status);
                        return;
                    }
                }
            }

            if (_seclEnabled) {
                // If calling this message hook can be deferred until after admission, then this
                // block can be removed and the hook can be called unconditionally in
                // _establishThenStartSession().
                if (!expectsProxyHeader) {
                    MessageHooks::onConnectionEstablished(*session);
                }
                ScopeGuard unadmit([&] { _admittedNotStarted.fetchAndSubtract(1); });
                if (_sessionManager->refuseIfAtSessionLimit(*session,
                                                            _admittedNotStarted.fetchAndAdd(1))) {
                    return;
                }

                ListenerInterface* establishingListener = record.listener;
                bool exempt = false;

                if (SessionEstablishmentRateLimiter::isExemptedByBypassList(*session)) {
                    exempt = true;
                    _establishmentExempted.incrementRelaxed();
                    if (_listenerInterfacePriorityPort &&
                        establishingListener != _listenerInterfacePriorityPort.get()) {
                        establishingListener = _listenerInterfacePriorityPort.get();
                        session->moveSocketTo(asio::make_strand(static_cast<asio::io_context&>(
                            *establishingListener->getEstablishmentReactor())));
                    }
                }

                ScopeGuard untrackEstablishing([&] {
                    establishingListener->untrackSession(session);
                    establishingListener->recordEstablishment(boost::none);
                });

                switch (establishingListener->tryAdmitSession(
                    session, exempt && !_listenerInterfacePriorityPort)) {
                    case AsioTransportLayer::ListenerInterface::AdmissionResult::kAdmit: {
                        _establishThenStartSession(session, *establishingListener);
                        untrackEstablishing.dismiss();
                        unadmit.dismiss();
                        break;
                    }
                    case AsioTransportLayer::ListenerInterface::AdmissionResult::kReject: {
                        static logv2::SeveritySuppressor severitySuppressor{
                            Seconds(10), logv2::LogSeverity::Info(), logv2::LogSeverity::Debug(2)};
                        _discardedDueToMaxPendingEstablishment.incrementRelaxed();
                        LOGV2_DEBUG(13921803,
                                    severitySuppressor().toInt(),
                                    "Rejecting connection due to reaching the limit on connections "
                                    "pending establishment",
                                    "remote"_attr = session->remote(),
                                    "limit"_attr =
                                        gIngressEstablishmentMaxPendingConnections.loadRelaxed(),
                                    "rejected"_attr = _discardedDueToMaxPendingEstablishment.get());
                        untrackEstablishing.dismiss();
                        return;
                    }
                    case AsioTransportLayer::ListenerInterface::AdmissionResult::kStopped: {
                        LOGV2_DEBUG(13921804,
                                    3,
                                    "Unable to establish connection: transport layer in shutdown");
                        untrackEstablishing.dismiss();
                        return;
                    }
                }
            } else if (expectsProxyHeader) {
                // This session is not counted towards the number of accepted connections until
                // the server receives the proxy header and moves the session to
                // `SessionManager`. Therefore, the server may go above the ingress connection
                // limits if it is waiting to receive the proxy header for many accepted
                // connections. Thus, the server limits the number of connections received on
                // the proxy port that are yet to provide the proxy header.
                auto token = _makeParseProxyTokenIfPossible();
                if (MONGO_unlikely(!token)) {
                    static logv2::SeveritySuppressor severitySuppressor{
                        Seconds(10), logv2::LogSeverity::Info(), logv2::LogSeverity::Debug(2)};
                    _discardedDueToMaximumPendingOnProxyHeader.incrementRelaxed();
                    LOGV2_DEBUG(
                        11246701,
                        severitySuppressor().toInt(),
                        "Rejecting proxy connection due to reaching the limit on connections "
                        "pending on proxy protocol header",
                        "remote"_attr = session->remote(),
                        "limit"_attr = gProxyProtocolMaximumPendingConnections.loadRelaxed(),
                        "rejected"_attr = _discardedDueToMaximumPendingOnProxyHeader.get());
                    return;
                }
                session->pollForProxyProtocolHeader(_listenerInterfaceMainPort->getReactor())
                    .getAsync([this, session = std::move(session), t = std::move(token)](Status s) {
                        if (s.isOK()) {
                            _tryStartSession(std::move(session));
                        }
                        // We will release the token (i.e. `t`) as we leave this function.
                    });
            } else {
                _sessionManager->startSession(std::move(session));
            }
        } catch (const asio::system_error& e) {
            // Swallow connection reset errors.
            if (!isConnectionResetError(e.code())) {
                LOGV2_WARNING(
                    5746600, "Error accepting new connection", "error"_attr = e.code().message());
            }
        } catch (const DBException& e) {
            logAcceptError(e);
        }
    };

    if (_seclEnabled) {
        // Accept into the listener's establishment reactor, so that establishment can proceed
        // asynchronously. The socket moves to the inactive ingress reactor afterward.
        acceptor.async_accept(asio::make_strand(static_cast<asio::io_context&>(
                                  *record.listener->getEstablishmentReactor())),
                              std::move(onAccept));
    } else {
        acceptor.async_accept(*_ingressReactor, std::move(onAccept));
    }
}

void AsioTransportLayer::_establishThenStartSession(std::shared_ptr<AsioSession> session,
                                                    ListenerInterface& listener) {
    const auto admittedAt = std::chrono::steady_clock::now();
    const auto deadline =
        admittedAt + std::chrono::milliseconds(gIngressEstablishmentTimeoutMillis.load());
    asio::post(
        session->getSocket().get_executor(), [this, session, &listener, admittedAt, deadline] {
            const bool expectsProxyHeader =
                session->isConnectedToLoadBalancerPort() || session->isConnectedToProxyUnixSocket();
            auto proxyHeaderParsed = expectsProxyHeader
                ? session->sourceProxyProtocolHeader(deadline)
                : Future<void>::makeReady();
            std::move(proxyHeaderParsed)
                .then([session, expectsProxyHeader, deadline] {
                    if (expectsProxyHeader) {
                        MessageHooks::onConnectionEstablished(*session);
                    }
                    return session->doSessionEstablishment(deadline);
                })
                .getAsync([this, session, &listener, admittedAt](Status status) {
                    boost::optional<Microseconds> establishedAfter;
                    ON_BLOCK_EXIT([&] {
                        _admittedNotStarted.fetchAndSubtract(1);
                        listener.recordEstablishment(establishedAfter);
                    });

                    const bool mayStart = listener.untrackSession(session);
                    if (!status.isOK()) {
                        return;
                    }

                    if (_isShutdown.load() || !mayStart) {
                        session->end();
                        return;
                    }

                    try {
                        session->moveSocketTo(
                            static_cast<asio::io_context&>(*_ingressReactor).get_executor());
                    } catch (const asio::system_error& e) {
                        LOGV2_DEBUG(13929401,
                                    1,
                                    "Unable to move established connection to the ingress reactor",
                                    "remote"_attr = session->remote(),
                                    "error"_attr = e.code().message());
                        session->end();
                        return;
                    }

                    const auto elapsed =
                        duration_cast<Microseconds>(std::chrono::steady_clock::now() - admittedAt);
                    if (_tryStartSession(session)) {
                        establishedAfter = elapsed;
                    }
                });
        });
}

bool AsioTransportLayer::_tryStartSession(std::shared_ptr<AsioSession> session) {
    invariant(!!_sessionManager);
    try {
        if (_seclEnabled) {
            _sessionManager->startAdmittedSession(std::move(session));
        } else {
            _sessionManager->startSession(std::move(session));
        }
        return true;
    } catch (const DBException& e) {
        logAcceptError(e);
        return false;
    }
}

SessionStatsResult AsioTransportLayer::collectReplicationSessionStats() {
    std::scoped_lock lock(_replicationSessionLock);
    int64_t errorCount = 0;
    std::vector<SessionStats> stats;
    std::erase_if(_replicationSessions,
                  [](const std::weak_ptr<AsioSession>& wp) { return wp.expired(); });
    stats.reserve(_replicationSessions.size());
#ifdef __linux__
    for (const auto& wp : _replicationSessions) {
        if (const auto sp = wp.lock()) {
            try {
                SessionStats stat = {.isIngress = sp->isIngress(),
                                     .peerId = getReplicationId(sp.get())};
                auto& socket = sp->getSocket();

                TcpInfoOption tcpi;
                socket.get_option(tcpi);
                stat.congestionWindowSizeBytes = tcpi->tcpi_snd_cwnd;

                asio::socket_base::receive_buffer_size rcvSize;
                socket.get_option(rcvSize);
                stat.receiveBufferSizeBytes = rcvSize.value();

                asio::socket_base::send_buffer_size sendSize;
                socket.get_option(sendSize);
                stat.sendBufferSizeBytes = sendSize.value();

                asio::socket_base::bytes_readable rcvBytes;
                socket.io_control(rcvBytes);
                stat.receiveBufferBytes = static_cast<int64_t>(rcvBytes.get());

                SendQueueBytes sendBytes;
                socket.io_control(sendBytes);
                stat.sendBufferBytes = sendBytes.get();

                stats.push_back(stat);
            } catch (const asio::system_error& e) {
                static logv2::SeveritySuppressor suppressor{
                    Seconds(10), logv2::LogSeverity::Warning(), logv2::LogSeverity::Debug(2)};
                LOGV2_DEBUG(13510401,
                            suppressor().toInt(),
                            "Error getting replication socket information",
                            "error"_attr = e.what());
                errorCount++;
            }
        }
    }
#endif
    return {.stats = stats, .errorCount = errorCount};
}

void AsioTransportLayer::registerReplicationSession(std::shared_ptr<Session> session) {
    std::scoped_lock lock(_replicationSessionLock);
    const auto asioSession = dynamic_pointer_cast<AsioSession>(session);
    invariant(asioSession, "All replication sessions should be AsioSessions");
    _replicationSessions.push_back(std::move(asioSession));
}

void AsioTransportLayer::_trySetListenerSocketBacklogQueueDepth(GenericAcceptor& acceptor) {
#ifdef __linux__
    try {
        if (!isTcp(acceptor.local_endpoint().protocol()))
            return;
        auto matchingRecord = std::ranges::find_if(
            _listenerInterfaceMainPort->getAcceptorRecords(), [&](const auto& record) {
                return acceptor.local_endpoint() == record->acceptor.local_endpoint();
            });
        if (_listenerInterfacePriorityPort &&
            matchingRecord == std::end(_listenerInterfaceMainPort->getAcceptorRecords())) {
            // No match with the main ports acceptors, search over the priority port acceptors
            matchingRecord = std::ranges::find_if(
                _listenerInterfacePriorityPort->getAcceptorRecords(), [&](const auto& record) {
                    return acceptor.local_endpoint() == record->acceptor.local_endpoint();
                });
            invariant(matchingRecord !=
                      std::ranges::end(_listenerInterfacePriorityPort->getAcceptorRecords()));
        } else {
            invariant(matchingRecord !=
                      std::ranges::end(_listenerInterfaceMainPort->getAcceptorRecords()));
        }

        TcpInfoOption tcpi;
        acceptor.get_option(tcpi);
        (*matchingRecord)->backlogQueueDepth.store(tcpi->tcpi_unacked);
    } catch (const asio::system_error& e) {
        // Swallow connection reset errors.
        if (!isConnectionResetError(e.code())) {
            LOGV2_WARNING(7006800,
                          "Error retrieving tcp acceptor socket queue length",
                          "error"_attr = e.code().message());
        }
    }
#endif
}

#ifdef MONGO_CONFIG_SSL
SSLParams::SSLModes AsioTransportLayer::sslMode() const {
    return static_cast<SSLParams::SSLModes>(getSSLGlobalParams().sslMode.load());
}

Status AsioTransportLayer::rotateCertificates(std::shared_ptr<SSLManagerInterface> manager,
                                              bool asyncOCSPStaple) {
    if (manager &&
        manager->getSSLManagerMode() == SSLManagerInterface::SSLManagerMode::TransientNoOverride) {
        return Status(ErrorCodes::InternalError,
                      "Should not rotate transient SSL manager's certificates");
    }
    auto contextOrStatus = _createSSLContext(manager, sslMode(), asyncOCSPStaple);
    if (!contextOrStatus.isOK()) {
        return contextOrStatus.getStatus();
    }
    _sslContext = std::move(contextOrStatus.getValue());
    return Status::OK();
}

StatusWith<std::shared_ptr<const transport::SSLConnectionContext>>
AsioTransportLayer::_createSSLContext(std::shared_ptr<SSLManagerInterface>& manager,
                                      SSLParams::SSLModes sslMode,
                                      bool asyncOCSPStaple) const {

    std::shared_ptr<SSLConnectionContext> newSSLContext = std::make_shared<SSLConnectionContext>();
    newSSLContext->manager = manager;
    const auto& sslParams = getSSLGlobalParams();

    if (sslMode != SSLParams::SSLMode_disabled && _listenerOptions.isIngress()) {
        invariant(manager, "SSLManager must be set when SSL is not disabled");
        newSSLContext->ingress = std::make_unique<asio::ssl::context>(asio::ssl::context::sslv23);

        Status status = newSSLContext->manager->initSSLContext(
            newSSLContext->ingress->native_handle(),
            sslParams,
            SSLManagerInterface::ConnectionDirection::kIncoming);
        if (!status.isOK()) {
            return status;
        }

        std::weak_ptr<const SSLConnectionContext> weakContextPtr = newSSLContext;
        manager->registerOwnedBySSLContext(weakContextPtr);
        auto resp = newSSLContext->manager->stapleOCSPResponse(
            newSSLContext->ingress->native_handle(), asyncOCSPStaple);

        if (!resp.isOK()) {
            // The stapleOCSPResponse call above may have started a periodic OCSP fetch job
            // on a separate thread which keeps a copy of the manager shared pointer.
            // This stops that thread so that the transient manager can be destructed.
            newSSLContext->manager->stopJobs();
            return Status(ErrorCodes::InvalidSSLConfiguration,
                          str::stream()
                              << "Can not staple OCSP Response. Reason: " << resp.reason());
        }
    }

    if (_listenerOptions.isEgress() && newSSLContext->manager) {
        newSSLContext->egress = std::make_unique<asio::ssl::context>(asio::ssl::context::sslv23);
        Status status = newSSLContext->manager->initSSLContext(
            newSSLContext->egress->native_handle(),
            sslParams,
            SSLManagerInterface::ConnectionDirection::kOutgoing);
        if (!status.isOK()) {
            return status;
        }
        if (manager->getSSLManagerMode() ==
            SSLManagerInterface::SSLManagerMode::TransientNoOverride) {
            newSSLContext->targetClusterURI =
                newSSLContext->manager->getTargetedClusterConnectionString();
        }
    }
    return newSSLContext;
}

StatusWith<std::shared_ptr<const transport::SSLConnectionContext>>
AsioTransportLayer::createTransientSSLContext(const TransientSSLParams& transientSSLParams) {
    try {
        auto coordinator = SSLManagerCoordinator::get();
        if (!coordinator) {
            return Status(ErrorCodes::InvalidSSLConfiguration,
                          "SSLManagerCoordinator is not initialized");
        }
        auto manager = coordinator->createTransientSSLManager(transientSSLParams);
        invariant(manager);

        return _createSSLContext(manager, sslMode(), /*asyncOCSPStaple=*/true);
    } catch (...) {
        LOGV2_DEBUG(9079000,
                    1,
                    "Exception in createTransientSSLContext",
                    "error"_attr = describeActiveException());
        throw;
    }
}

#endif

#ifdef __linux__
BatonHandle AsioTransportLayer::makeBaton(OperationContext* opCtx) const {
    return std::make_shared<AsioNetworkingBaton>(this, opCtx);
}
#endif

#ifndef _WIN32
bool AsioTransportLayer::isProxyUnixDomainSocket(const std::string& path) const {
    return _proxyUnixSocketAddrs.contains(path);
}
#endif

}  // namespace transport
}  // namespace mongo
