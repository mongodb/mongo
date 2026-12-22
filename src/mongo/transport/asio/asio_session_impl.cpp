// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/transport/asio/asio_session_impl.h"

#include "mongo/base/checked_cast.h"
#include "mongo/base/counter.h"
#include "mongo/config.h"
#include "mongo/db/auth/auth_options_gen.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/service_context.h"
#include "mongo/db/stats/counters.h"
#include "mongo/logv2/log.h"
#include "mongo/logv2/log_severity_suppressor.h"
#include "mongo/transport/asio/asio_utils.h"
#include "mongo/transport/ingress_handshake_metrics.h"
#include "mongo/transport/message_filter_hooks.h"
#include "mongo/transport/proxy_protocol_header_parser.h"
#include "mongo/transport/proxy_protocol_tlv_extraction.h"
#include "mongo/transport/session_manager_common.h"
#include "mongo/transport/session_util.h"
#include "mongo/transport/transport_options_gen.h"
#include "mongo/util/active_exception_witness.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/future_util.h"
#include "mongo/util/net/connection_purpose.h"
#include "mongo/util/net/socket_utils.h"

#include <array>
#include <string_view>

#ifndef _WIN32
#include <unistd.h>
#endif

#include <asio/detail/socket_option.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kNetwork

namespace mongo::transport {
using namespace std::literals::string_view_literals;

MONGO_FAIL_POINT_DEFINE(asioTransportLayerShortOpportunisticReadWrite);
MONGO_FAIL_POINT_DEFINE(asioTransportLayerSessionPauseBeforeSetSocketOption);
MONGO_FAIL_POINT_DEFINE(asioTransportLayerBlockBeforeOpportunisticRead);
MONGO_FAIL_POINT_DEFINE(asioTransportLayerBlockBeforeAddSession);
MONGO_FAIL_POINT_DEFINE(proxyUnixDomainSocketPeerCredentialValidationOverride);

namespace {

using NoDelayOption = SocketOption<IPPROTO_TCP, TCP_NODELAY>;
using KeepAliveOption = SocketOption<SOL_SOCKET, SO_KEEPALIVE>;

template <int optionName>
class ASIOSocketTimeoutOption
    : public asio::detail::socket_option::timeout<SOL_SOCKET, optionName> {
    using Base = asio::detail::socket_option::timeout<SOL_SOCKET, optionName>;

public:
    explicit ASIOSocketTimeoutOption(Milliseconds timeoutVal)
        : Base(timeoutVal.toSystemDuration()) {}

    BSONObj toBSON() const {
        return BSONObjBuilder{}
            .append("level", Base::level())
            .append("name", Base::name())
            .append("data", hexdump(Base::data(), sizeof(*Base::data())))
            .append("milliseconds", duration_cast<Milliseconds>(Base::value()).count())
            .obj();
    }
};

Status makeCanceledStatus() {
    return {ErrorCodes::CallbackCanceled, "Operation was canceled"};
}

template <typename OpType, typename Stream, typename MutableBufferSequence>
size_t doOperation(OpType op, Stream& stream, MutableBufferSequence buffers, std::error_code& ec) {
    size_t bytesTransferred = 0;
    do {
        const size_t size = op(stream, buffers, ec);
        // Account for bytes transferred during the latest operation.
        bytesTransferred += size;
        buffers += size;
    } while (ec == asio::error::interrupted);
    return bytesTransferred;
}

template <typename Stream, typename MutableBufferSequence>
size_t readFromStream(Stream& stream, MutableBufferSequence buffers, std::error_code& ec) {
    return doOperation(
        [](auto& stream, auto& buffers, auto& ec) { return asio::read(stream, buffers, ec); },
        stream,
        std::move(buffers),
        ec);
}

template <typename Stream, typename MutableBufferSequence>
size_t writeToStream(Stream& stream, MutableBufferSequence buffers, std::error_code& ec) {
    return doOperation(
        [](auto& stream, auto& buffers, auto& ec) { return asio::write(stream, buffers, ec); },
        stream,
        std::move(buffers),
        ec);
}

int getExceptionLogSeverityLevel() {
    static logv2::SeveritySuppressor logSeverity{
        Seconds{30}, logv2::LogSeverity::Info(), logv2::LogSeverity::Debug(1)};

    return logSeverity().toInt();
}

int getMessageSizeErrorLogSeverityLevel() {
    static logv2::SeveritySuppressor logSeverity{Seconds{gMessageSizeErrorRateSec},
                                                 logv2::LogSeverity::Info(),
                                                 logv2::LogSeverity::Debug(1)};

    return logSeverity().toInt();
}

std::string makeTLVString(const std::vector<ProxiedSupplementaryDataEntry>& tlvData) {
    std::ostringstream tlvStringStream;
    for (const auto& tlv : tlvData) {
        tlvStringStream << fmt::format("{:#04x}", tlv.type) << ":" << tlv.data << ",";
    }

    auto tlvString = tlvStringStream.str();
    if (!tlvString.empty()) {
        // Pop off the last comma if we had any TLVs.
        tlvString.pop_back();
    }
    return tlvString;
};

auto& totalMessageSizeErrorsPreAuth =
    *MetricBuilder<Counter64>("network.totalMessageSizeErrorPreAuth");
auto& totalMessageSizeErrorsPostAuth =
    *MetricBuilder<Counter64>("network.totalMessageSizeErrorPostAuth");

void closeNativeHandle(AsioSession::GenericSocket::native_handle_type fd) {
#ifdef _WIN32
    (void)::closesocket(fd);
#else
    (void)::close(fd);
#endif
}

/**
 * Returns true if authentication restrictions are applied to the origin client address rather than
 * the peer address.
 */
bool authRestrictionUsesOriginClientSource() {
    return clientSourceAuthenticationRestrictionMode == "origin";
}

}  // namespace


CommonAsioSession::CommonAsioSession(
    AsioTransportLayer* tl,
    GenericSocket socket,
    bool isIngressSession,
    Endpoint endpoint,
    std::shared_ptr<const SSLConnectionContext> transientSSLContext)
    : AsioSession(isIngressSession), _socket(std::move(socket)), _tl(tl) {
    auto sev = kDebugBuild ? logv2::LogSeverity::Info() : logv2::LogSeverity::Debug(3);
    try {
        auto localEndpoint = getLocalEndpoint(_socket, "AsioSession get local endpoint", sev);
        auto family = endpointToSockAddr(localEndpoint).getType();
        if (family == AF_INET || family == AF_INET6) {
            asioTransportLayerSessionPauseBeforeSetSocketOption.pauseWhileSet();
            setSocketOption(_socket, NoDelayOption(true), "session no delay", sev);
            setSocketOption(_socket, KeepAliveOption(true), "session keep alive", sev);
            setSocketKeepAliveParams(_socket.native_handle(), sev);
        }

        _localAddr = endpointToSockAddr(localEndpoint);
    } catch (...) {
        LOGV2_DEBUG(9079001,
                    1,
                    "Exception in CommonAsioSession constructor",
                    "error"_attr = describeActiveException());
        throw;
    }

    if (endpoint == Endpoint()) {
        // Inbound connection, query socket for remote.
        auto remoteEndpoint = getRemoteEndpoint(_socket, "AsioSession get remote endpoint", sev);
        _remoteAddr = endpointToSockAddr(remoteEndpoint);
    } else {
        // Outbound connection, get remote from resolved endpoint.
        // Necessary for TCP_FASTOPEN where the remote isn't connected yet.
        _remoteAddr = endpointToSockAddr(endpoint);
    }

    try {
        const std::string localAddrWithPort = _localAddr.toString(true);
        _local = HostAndPort(localAddrWithPort);
        if (tl->loadBalancerPort()) {
            _isConnectedToLoadBalancerPort = _local.port() == *tl->loadBalancerPort();
        }
        if (tl->priorityPort()) {
#ifdef __linux__
            _isConnectedToPriorityPort = _localAddr.isIP()
                ? _local.port() == *tl->priorityPort()
                : parsePortFromUnixSockPath(localAddrWithPort) == *tl->priorityPort();
#else
            _isConnectedToPriorityPort = _local.port() == *tl->priorityPort();
#endif
        }
#ifndef _WIN32
        _isConnectedToProxyUnixSocket =
            (!_localAddr.isIP() && tl->isProxyUnixDomainSocket(localAddrWithPort));
#endif
    } catch (...) {
        LOGV2_DEBUG(9079002,
                    1,
                    "Exception in CommonAsioSession constructor",
                    "error"_attr = describeActiveException());
        throw;
    }

    try {
        _remote = HostAndPort(_remoteAddr.toString(true));
        _restrictionEnvironment = RestrictionEnvironment(_remoteAddr, _localAddr);
    } catch (...) {
        LOGV2_DEBUG(9079003,
                    1,
                    "Exception in CommonAsioSession constructor",
                    "error"_attr = describeActiveException());
        throw;
    }
#ifdef MONGO_CONFIG_SSL
    _sslContext = transientSSLContext ? transientSSLContext : tl->sslContext();
    if (transientSSLContext) {
        logv2::DynamicAttributes attrs;
        if (transientSSLContext->targetClusterURI) {
            attrs.add("targetClusterURI", *transientSSLContext->targetClusterURI);
        }
        attrs.add("isIngress", isIngressSession);
        attrs.add("connectionId", id());
        attrs.add("remote", remote());
        LOGV2(5271001, "Initializing the AsioSession with transient SSL context", attrs);
    }
#endif
}

#ifdef __APPLE__
StatusWith<gid_t> getPeerGid(AsioSession::GenericSocket::native_handle_type handle) {
    [[maybe_unused]] uid_t remoteUid;
    gid_t remoteGid;
    if (::getpeereid(handle, &remoteUid, &remoteGid) != 0)
        return Status(ErrorCodes::InternalError, errorMessage(lastSocketError()));
    return remoteGid;
}
#endif

#ifdef __linux__
StatusWith<gid_t> getPeerGid(AsioSession::GenericSocket::native_handle_type handle) {
    struct ucred credentials;
    socklen_t optLen = sizeof(credentials);
    if (::getsockopt(handle, SOL_SOCKET, SO_PEERCRED, &credentials, &optLen) != 0)
        return Status(ErrorCodes::InternalError, errorMessage(lastSocketError()));
    return credentials.gid;
}
#endif  // __linux__

Status CommonAsioSession::validateProxyUnixSocketPeerPermissions() {
#ifndef _WIN32
    auto peerCreds = getPeerGid(getSocket().native_handle());
    if (!peerCreds.isOK())
        return peerCreds.getStatus();
    gid_t remoteGid = peerCreds.getValue();
    gid_t expectedGid =
        serverGlobalParams.proxySocketGid ? *serverGlobalParams.proxySocketGid : ::getegid();

    if (auto fp = proxyUnixDomainSocketPeerCredentialValidationOverride.scoped();
        MONGO_unlikely(fp.isActive()))
        if (auto data = fp.getData()["data"]; data.ok()) {
            if (auto code = data["code"]; code.ok())
                return Status(static_cast<ErrorCodes::Error>(code.numberInt()), "Failpoint result");
            if (auto gid = data["remoteGid"]; gid.ok())
                remoteGid = gid.Int();
        }

    if (expectedGid != remoteGid)
        return Status(ErrorCodes::Unauthorized,
                      fmt::format("Proxy unix domain socket peer GID mismatch: expected {}, got {}",
                                  expectedGid,
                                  remoteGid));

    return Status::OK();
#endif
    MONGO_UNREACHABLE;
}


void CommonAsioSession::end() {
    std::error_code ec;
    {
        std::lock_guard lg(_sslSocketLock);
        GenericSocket& sock = getSocket();
        // The socket might have no native handle; for example, if `moveSocketTo` failed to move it
        // and then failed to move it back. Then there's nothing to shut down, and `.shutdown` would
        // only yield `asio::error::bad_descriptor`.
        if (!sock.is_open()) {
            return;
        }
        (void)sock.shutdown(GenericSocket::shutdown_both, ec);
    }
    if ((ec) && (ec != asio::error::not_connected)) {
        LOGV2_ERROR(23841, "Error shutting down socket", "error"_attr = ec.message());
    }
}

StatusWith<Message> CommonAsioSession::sourceMessage() try {
    ensureSync();
    return sourceMessageImpl().getNoThrow();
} catch (const DBException& ex) {
    return ex.toStatus();
}

Future<Message> CommonAsioSession::asyncSourceMessage(const BatonHandle& baton) try {
    ensureAsync();
    return sourceMessageImpl(baton);
} catch (const DBException& ex) {
    return ex.toStatus();
}

Status CommonAsioSession::waitForData() try {
    ensureSync();
    if (isDataBuffered()) {
        return Status::OK();
    }
    asio::error_code ec;
    (void)getSocket().wait(asio::ip::tcp::socket::wait_read, ec);
    return errorCodeToStatus(ec, "waitForData");
} catch (const DBException& ex) {
    return ex.toStatus();
}

Future<void> CommonAsioSession::asyncWaitForData() try {
    ensureAsync();
    if (isDataBuffered()) {
        return Future<void>::makeReady();
    }
    return getSocket().async_wait(asio::ip::tcp::socket::wait_read, UseFuture{});
} catch (const DBException& ex) {
    return ex.toStatus();
}

Status CommonAsioSession::sinkMessage(Message message) try {
    ensureSync();
    return sinkMessageImpl(std::move(message)).getNoThrow();
} catch (const DBException& ex) {
    return ex.toStatus();
}

Future<void> CommonAsioSession::asyncSinkMessage(Message message, const BatonHandle& baton) try {
    ensureAsync();
    return sinkMessageImpl(std::move(message), baton);
} catch (const DBException& ex) {
    return ex.toStatus();
}

Future<void> CommonAsioSession::sinkMessageImpl(Message message, const BatonHandle& baton) {
    _asyncOpState.start();
    return write(asio::buffer(message.buf(), message.size()), baton)
        .then([this, message /*keep the buffer alive*/]() {
            auto connectionType = isIngress() ? NetworkCounter::ConnectionType::kIngress
                                              : NetworkCounter::ConnectionType::kEgress;
            globalNetworkCounter().hitPhysicalOut(
                connectionType, message.size(), getConnectionPurpose(this), getReplicationId(this));
        })
        .onCompletion([this](Status status) {
            _asyncOpState.complete();
            return status;
        });
}

void CommonAsioSession::cancelAsyncOperations(const BatonHandle& baton) {
    LOGV2_DEBUG(4615608,
                3,
                "Canceling outstanding I/O operations on connection to remote",
                "remote"_attr = _remote);
    std::lock_guard lk(_asyncOpMutex);
    _asyncOpState.cancel();
    if (baton && baton->networking() && baton->networking()->cancelSession(*this)) {
        // If we have a baton, it was for networking, and it owned our session, then we're done.
        return;
    }

    getSocket().cancel();
}

void CommonAsioSession::setTimeout(boost::optional<Milliseconds> timeout) {
    invariant(!timeout || timeout->count() > 0);
    _configuredTimeout = timeout;
}

bool CommonAsioSession::isConnected() {
    // socket.is_open() only returns whether the socket is a valid file descriptor and
    // if we haven't marked this socket as closed already.
    if (!getSocket().is_open())
        return false;

    unsigned events = POLLIN;
    unsigned disconnectedEvents = POLLERR | POLLHUP | POLLNVAL;
#ifdef __linux__
    // POLLRDHUP reports that the peer has shut down its write side. Without it, data the peer
    // sent before disconnecting keeps POLLIN set and the peek below succeeding, so a session
    // with buffered unread data would be reported as connected indefinitely.
    events |= POLLRDHUP;
    disconnectedEvents |= POLLRDHUP;
#endif
    auto swPollEvents = pollASIOSocket(getSocket(), events, Milliseconds{0});
    if (!swPollEvents.isOK()) {
        if (swPollEvents != ErrorCodes::NetworkTimeout) {
            LOGV2_WARNING(4615609,
                          "Failed to poll socket for connectivity check",
                          "error"_attr = swPollEvents.getStatus());
            return false;
        }
        return true;
    }

    auto revents = swPollEvents.getValue();
    if (revents & disconnectedEvents) {
        return false;
    }
    if (revents & POLLIN) {
        try {
            char testByte;
            const auto bytesRead =
                peekASIOStream(getSocket(), asio::buffer(&testByte, sizeof(testByte)));
            // Nothing to peek after POLLIN means the peer has shut down its write side: a
            // normal disconnect, not an error.
            return bytesRead == sizeof(testByte);
        } catch (const DBException& e) {
            LOGV2_WARNING(4615610, "Failed to check socket connectivity", "error"_attr = e);
            return false;
        }
    }

    return false;
}

bool CommonAsioSession::waitForPeerDisconnectUntil(Date_t deadline) {
    invariant(
        _blockingMode == sync,
        "waitForPeerDisconnectUntil is only safe on a sync-mode session where the asio reactor "
        "is not touching the socket");

    if (!getSocket().is_open()) {
        return true;
    }

    const auto remaining = deadline - Date_t::now();
    if (remaining.count() <= 0) {
        return false;
    }

    auto swPollEvents = pollASIOSocket(getSocket(), POLLRDHUP | POLLHUP, remaining);
    if (!swPollEvents.isOK()) {
        // A NetworkTimeout means the poll timed out without observing a disconnect, so the peer is
        // still connected. Any other error indicates the socket itself is broken which we treat as
        // a disconnect.
        return swPollEvents != ErrorCodes::NetworkTimeout;
    }
    // The poll returned an event before the deadline. We only asked for POLLRDHUP|POLLHUP (plus the
    // always-reported POLLERR/POLLNVAL), so any event here means the peer is gone or the socket
    // is in error.
    return true;
}

#ifdef MONGO_CONFIG_SSL

const std::shared_ptr<SSLManagerInterface>& CommonAsioSession::getSSLManager() const {
    return _sslContext->manager;
}

const SSLConfiguration* CommonAsioSession::getSSLConfiguration() const {
    if (!_sslContext->manager) {
        return nullptr;
    }
    return &_sslContext->manager->getSSLConfiguration();
}

Status CommonAsioSession::buildSSLSocket(const HostAndPort& target) {
    invariant(!_sslSocket, "SSL socket is already constructed");
    if (!_sslContext->egress) {
        return Status(ErrorCodes::SSLHandshakeFailed, "SSL requested but SSL support is disabled");
    }
    _sslSocket.emplace(std::move(_socket), *_sslContext->egress, removeFQDNRoot(target.host()));
    return Status::OK();
}

Future<void> CommonAsioSession::handshakeSSLForEgress(const HostAndPort& target) {
    invariant(_sslSocket, "SSL Socket expected to be built");
    auto doHandshake = [&] {
        if (_blockingMode == sync) {
            std::error_code ec;
            (void)_sslSocket->handshake(asio::ssl::stream_base::client, ec);
            return futurize(ec);
        } else {
            return _sslSocket->async_handshake(asio::ssl::stream_base::client, UseFuture{});
        }
    };
    auto tlsPool = _tl->tlsHandshakePool();
    return doHandshake()
        .thenRunOn(tlsPool)
        .then([this, target, tlsPool] {
            _ranHandshake = true;

            return getSSLManager()
                ->parseAndValidatePeerCertificate(_sslSocket->native_handle(),
                                                  _sslSocket->get_sni(),
                                                  target.host(),
                                                  target,
                                                  tlsPool)
                .then([this](SSLPeerInfo info) {
                    auto& sslPeerInfo = SSLPeerInfo::forSession(shared_from_this());
                    tassert(
                        10355701, "SSLPeerInfo is not empty during egress handshake", !sslPeerInfo);
                    sslPeerInfo = std::make_shared<SSLPeerInfo>(info);
                });
        })
        .unsafeToInlineFuture();
}
#endif

void AsyncAsioSession::ensureSync() {
    invariant(false, "Attempted to use AsyncAsioSession in sync mode.");
}

void SyncAsioSession::ensureSync() {
    asio::error_code ec;
    if (_blockingMode != sync) {
        (void)getSocket().non_blocking(false, ec);
        fassert(40490, errorCodeToStatus(ec, "ensureSync non_blocking"));
        _blockingMode = sync;
    }

    if (_socketTimeout != _configuredTimeout) {
        // Change boost::none (which means no timeout) into a zero value for the socket option,
        // which also means no timeout.
        auto timeout = _configuredTimeout.value_or(Milliseconds{0});
        setSocketOption(getSocket(),
                        ASIOSocketTimeoutOption<SO_SNDTIMEO>(timeout),
                        "session send timeout",
                        logv2::LogSeverity::Info(),
                        ec);
        uassertStatusOK(errorCodeToStatus(ec, "ensureSync session send timeout"));

        setSocketOption(getSocket(),
                        ASIOSocketTimeoutOption<SO_RCVTIMEO>(timeout),
                        "session receive timeout",
                        logv2::LogSeverity::Info(),
                        ec);
        uassertStatusOK(errorCodeToStatus(ec, "ensureSync session receive timeout"));

        _socketTimeout = _configuredTimeout;
    }
}

void AsyncAsioSession::ensureAsync() {
    if (_blockingMode == async)
        return;

    // Socket timeouts currently only effect synchronous calls, so make sure the caller isn't
    // expecting a socket timeout when they do an async operation.
    invariant(!_configuredTimeout);

    asio::error_code ec;
    (void)getSocket().non_blocking(true, ec);
    fassert(50706, errorCodeToStatus(ec, "ensureAsync non_blocking"));
    _blockingMode = async;
}

void SyncAsioSession::ensureAsync() {
    invariant(false, "Attempted to use SyncAsioSession in async mode.");
}

CommonAsioSession::GenericSocket& CommonAsioSession::getSocket() {
#ifdef MONGO_CONFIG_SSL
    if (_sslSocket) {
        return static_cast<GenericSocket&>(_sslSocket->lowest_layer());
    }
#endif
    return _socket;
}

void CommonAsioSession::applyProxyParseResults(const ParserResults& results) {
    // The socket addresses TLV only applies to connections on the proxy unix domain socket, so
    // it is not parsed for other connections. The parsing throws if the header is not valid for
    // the configured mode.
    const auto socketAddrs = isConnectedToProxyUnixSocket()
        ? parseSocketAddrsTlv(getProxyUnixSocketSocketAddrsTlvMode(), results)
        : boost::optional<SocketAddrs>{};

    // There may not be any endpoints if this connection is directly from the proxy itself or the
    // information isn't available.
    if (results.endpoints) {
        _proxiedSrcRemoteAddr = results.endpoints->sourceAddress;
        _proxiedSrcEndpoint =
            HostAndPort(_proxiedSrcRemoteAddr->getAddr(), _proxiedSrcRemoteAddr->getPort());

        const auto& dstEndpointAddr = results.endpoints->destinationAddress;
        _proxiedDstEndpoint = HostAndPort(dstEndpointAddr.getAddr(), dstEndpointAddr.getPort());

        // The restriction environment was built from the connection's remote and local addresses in
        // the constructor.
        // - If the socket addresses TLV is available, this is a connection on the proxy unix
        //   socket. The restriction environment is replaced with an environment built from the
        //   TLV. In origin mode, the client source is the source address advertised in the proxy
        //   protocol header. In peer mode, it is the peer address in the TLV.
        // - Otherwise, the restriction environment is replaced only in origin mode with an
        //   environment built from the source address advertised in the proxy protocol header.
        if (socketAddrs) {
            const auto clientSource = authRestrictionUsesOriginClientSource()
                ? _proxiedSrcRemoteAddr.value()
                : socketAddrs->peer;
            _restrictionEnvironment = RestrictionEnvironment(clientSource, socketAddrs->listener);
        } else if (authRestrictionUsesOriginClientSource()) {
            _restrictionEnvironment =
                RestrictionEnvironment(_proxiedSrcRemoteAddr.value(), _localAddr);
        }

        LOGV2_DEBUG(11978400,
                    4,
                    "Proxy protocol header parsed",
                    "sourceAddress"_attr = results.endpoints->sourceAddress.toString(),
                    "sourcePort"_attr = results.endpoints->sourceAddress.getPort(),
                    "destinationAddress"_attr = results.endpoints->destinationAddress.toString(),
                    "destinationPort"_attr = results.endpoints->destinationAddress.getPort(),
                    "tlvs"_attr = makeTLVString(results.tlvs),
                    "sslTlvs"_attr = results.sslTlvs ? makeTLVString(results.sslTlvs->subTLVs) : "",
                    "bytesParsed"_attr = results.bytesParsed);
    } else {
        _proxiedSrcRemoteAddr = {};
        _proxiedSrcEndpoint = {};
        _proxiedDstEndpoint = {};
    }

    // Extract the SNI, DN and optional roles from the proxy protocol header TLVs if present and
    // apply them to the session's tags. This is used to populate the SSLPeerInfo for the session.
    applyProxyProtocolSSLPeerInfo(results, shared_from_this());
}

size_t CommonAsioSession::proxyProtocolMaxHeaderSize() const {
    return isConnectedToProxyUnixSocket()
        ? static_cast<size_t>(proxyUnixSocketMaximumHeaderSize.loadRelaxed())
        : kDefaultProxyProtocolHeaderReadSize;
}

Status CommonAsioSession::handleProxyProtocolError(Status s) {
    LOGV2_DEBUG(6067900,
                getExceptionLogSeverityLevel(),
                "Error while parsing proxy protocol header",
                "error"_attr = redact(s));
    end();
    return s;
}

ExecutorFuture<void> CommonAsioSession::pollForProxyProtocolHeader(const ReactorHandle& reactor) {
    invariant(isIngress());
    invariant(reactor);
    const Backoff kExponentialBackoff(Milliseconds(gProxyProtocolMaximumWaitBackoffMillis.load()),
                                      Milliseconds::max());
    const Seconds proxyHeaderTimeout{Seconds(gProxyProtocolTimeoutSecs.loadRelaxed())};
    const Date_t deadline = reactor->now() + proxyHeaderTimeout;

    const size_t headerReadSize = proxyProtocolMaxHeaderSize();

    auto buffer = std::make_shared<std::vector<char>>(headerReadSize);
    return AsyncTry([this, buffer, headerReadSize] {
               const auto bytesRead =
                   peekASIOStream(_socket, asio::buffer(buffer->data(), buffer->size()));
               MessageHooks::onProxyHeaderReceived(
                   *this, buffer->data(), bytesRead, isConnectedToProxyUnixSocket());
               return transport::parseProxyProtocolHeader(
                   std::string_view(buffer->data(), bytesRead),
                   isConnectedToProxyUnixSocket(),
                   headerReadSize);
           })
        .until([deadline, proxyHeaderTimeout, reactor](
                   StatusWith<boost::optional<ParserResults>> sw) {
            // When `proxyProtocolTimeoutSecs` is zero, this check fails even if the first peek
            // returned a complete header. Both `transport_options.idl` and `HandoffSession`
            // allow a complete header already buffered in the socket in that case.
            // TODO(SERVER-141372): Reconcile the differences in behavior.
            uassert(10382800,
                    fmt::format("Did not receive proxy protocol header within the time limit: {}",
                                proxyHeaderTimeout),
                    reactor->now() < deadline);

            return !sw.isOK() || sw.getValue();
        })
        .withBackoffBetweenIterations(kExponentialBackoff)
        .on(reactor, CancellationToken::uncancelable())
        .then([this, buffer](const boost::optional<ParserResults>& results) mutable {
            invariant(results);
            applyProxyParseResults(*results);

            // `opportunisticRead` expects to run as part of an asynchronous operation. We start the
            // operation below and make sure to mark it as completed, regardless of the completion
            // status of the future continuation returned by `opportunisticRead`.
            _asyncOpState.start();
            ScopeGuard guard([&] { _asyncOpState.complete(); });

            // Drain the read buffer.
            opportunisticRead(_socket, asio::buffer(buffer->data(), results->bytesParsed)).get();
        })
        .onError([this](Status s) { return handleProxyProtocolError(std::move(s)); });
}

namespace {

Status establishmentTimeoutStatus() {
    return {ErrorCodes::NetworkTimeout, "Connection establishment deadline expired"};
}

}  // namespace

Future<void> CommonAsioSession::sourceProxyProtocolHeader(
    std::chrono::steady_clock::time_point establishmentDeadline) {
    invariant(isIngress());
    if (std::chrono::steady_clock::now() >= establishmentDeadline) {
        return handleProxyProtocolError(establishmentTimeoutStatus());
    }

    return readProxyProtocolHeader(proxyProtocolMaxHeaderSize(), establishmentDeadline)
        .then([self = sharedThis()](const ParserResults& results) {
            self->applyProxyParseResults(results);
            self->_readAheadBytes.erase(self->_readAheadBytes.begin(),
                                        self->_readAheadBytes.begin() + results.bytesParsed);
            if (self->_readAheadBytes.empty()) {
                self->_readAheadBytes = std::vector<char>{};  // release the memory
            }
        })
        .onError([self = sharedThis(), establishmentDeadline](Status status) {
            // A timeout looks like `CallbackCanceled` due to `readProxyProtocolHeader`'s use of the
            // `asio::cancel_at` token.
            if (status == ErrorCodes::CallbackCanceled &&
                std::chrono::steady_clock::now() >= establishmentDeadline) {
                status = establishmentTimeoutStatus();
            }
            return self->handleProxyProtocolError(std::move(status));
        });
}

Future<ParserResults> CommonAsioSession::readProxyProtocolHeader(
    size_t maxHeaderSize, std::chrono::steady_clock::time_point deadline) {
    invariant(_readAheadBytes.size() < maxHeaderSize);
    const bool isUnixSocket = isConnectedToProxyUnixSocket();
    // Receives whatever has arrived (at least one byte), growing `_readAheadBytes` as needed, but
    // never beyond `maxHeaderSize`.
    return asio::async_read(_socket,
                            asio::dynamic_buffer(_readAheadBytes, maxHeaderSize),
                            asio::transfer_at_least(1),
                            asio::cancel_at(deadline, UseFuture{}))
        .then([this, deadline, isUnixSocket, maxHeaderSize](size_t) -> Future<ParserResults> {
            MessageHooks::onProxyHeaderReceived(
                *this, _readAheadBytes.data(), _readAheadBytes.size(), isUnixSocket);
            if (auto results = transport::parseProxyProtocolHeader(
                    std::string_view(_readAheadBytes.data(), _readAheadBytes.size()),
                    isUnixSocket,
                    maxHeaderSize)) {
                return std::move(*results);
            }
            return readProxyProtocolHeader(maxHeaderSize, deadline);
        });
}

void CommonAsioSession::moveSocketTo(const asio::any_io_executor& executor) {
    invariant(_blockingMode == unknown);
    std::lock_guard lg(_sslSocketLock);
    GenericSocket& socket = getSocket();
    socket = moveSocketToExecutor(socket, executor);
#ifdef MONGO_CONFIG_SSL
    if (_sslSocket) {
        _sslSocket->rebind_executor(socket.get_executor());
    }
#endif
}

void CommonAsioSession::cancelEstablishment() {
    std::lock_guard lg(_sslSocketLock);
    if (_establishmentFinished) {
        return;
    }
    asio::post(getSocket().get_executor(), [this, anchor = shared_from_this()] {
        std::lock_guard lg(_sslSocketLock);
        if (_establishmentFinished) {
            return;
        }
        std::error_code ignored;
        (void)getSocket().cancel(ignored);
    });
}

void CommonAsioSession::markEstablishmentFinished() {
    std::lock_guard lg(_sslSocketLock);
    _establishmentFinished = true;
}

Future<void> CommonAsioSession::doSessionEstablishment(
    std::chrono::steady_clock::time_point establishmentDeadline) {
    invariant(isIngress());
    // An already-buffered header could otherwise complete before an expired timer runs.
    if (std::chrono::steady_clock::now() >= establishmentDeadline) {
        markEstablishmentFinished();
        end();
        return establishmentTimeoutStatus();
    }

    // ssl::stream does not support per-operation cancellation, so asio::cancel_at cannot
    // bound the handshake. Instead, the timer cancels whatever is pending on the socket. It runs on
    // the socket's strand, so it never overlaps the reads and the handshake.
    struct Deadline {
        explicit Deadline(const GenericSocket::executor_type& executor) : timer(executor) {}
        asio::steady_timer timer;
        bool expired = false;
        bool finished = false;
    };
    auto deadline = std::make_shared<Deadline>(_socket.get_executor());
    deadline->timer.expires_at(establishmentDeadline);
    deadline->timer.async_wait([this, deadline, weak = weak_from_this()](std::error_code ec) {
        const auto anchor = weak.lock();
        if (ec || deadline->finished || !anchor) {
            return;
        }
        deadline->expired = true;
        std::lock_guard lg(_sslSocketLock);
        std::error_code ignored;
        (void)getSocket().cancel(ignored);
        // Also fails I/O started later by completions that were already queued.
        (void)getSocket().shutdown(GenericSocket::shutdown_both, ignored);
    });

    static constexpr auto kHeaderSize = sizeof(MSGHEADER::Value);
    auto header = std::make_shared<std::array<char, kHeaderSize>>();
    const size_t buffered = asio::buffer_copy(asio::buffer(*header), asio::buffer(_readAheadBytes));
    _readAheadBytes.erase(_readAheadBytes.begin(), _readAheadBytes.begin() + buffered);
    Future<size_t> headerRead = buffered == kHeaderSize
        ? Future<size_t>::makeReady(0)
        : Future<size_t>(
              asio::async_read(_socket,
                               asio::buffer(header->data() + buffered, kHeaderSize - buffered),
                               UseFuture{}));

#ifdef MONGO_CONFIG_SSL
    auto established =
        std::move(headerRead)
            .then([this, header](size_t) {
                return maybeHandshakeSSLForIngress(asio::buffer(*header));
            })
            .then([this, header](bool ranTLS) {
                if (!ranTLS) {
                    _readAheadBytes.insert(_readAheadBytes.begin(), header->begin(), header->end());
                }
                _ranHandshake = true;
                _sslMayHoldUnreadData = ranTLS;
            });
#else
    auto established = std::move(headerRead).then([this, header](size_t) {
        _readAheadBytes.insert(_readAheadBytes.begin(), header->begin(), header->end());
    });
#endif
    return std::move(established)
        .onCompletion([this, anchor = shared_from_this(), deadline](Status status) {
            // Runs on the socket's strand, so a cancellation that cancelEstablishment()
            // posted either runs before this, or sees the flag and leaves the socket alone once it
            // has moved to the ingress reactor.
            markEstablishmentFinished();
            deadline->finished = true;
            deadline->timer.cancel();
            // A final synchronous continuation that finishes before the timer runs wins.
            if (status.isOK() && !deadline->expired) {
                return status;
            }
            if (deadline->expired) {
                status = establishmentTimeoutStatus();
            }

            if (ErrorCodes::isNetworkError(status.code()) ||
                ErrorCodes::isInterruption(status.code()) ||
                status == ErrorCodes::CallbackCanceled) {
                LOGV2_DEBUG(13921800,
                            2,
                            "Network error while establishing ingress connection",
                            "remote"_attr = remote(),
                            "error"_attr = status);
            } else {
                LOGV2(13921801,
                      "Error establishing ingress connection. Ending connection from remote",
                      "error"_attr = status,
                      "remote"_attr = remote(),
                      "connectionId"_attr = id());
            }
            end();
            return status;
        });
}

Future<Message> CommonAsioSession::sourceMessageImpl(const BatonHandle& baton) {
    static constexpr auto kHeaderSize = sizeof(MSGHEADER::Value);

    auto headerBuffer = SharedBuffer::allocate(kHeaderSize);
    _asyncOpState.start();
    return read(asio::buffer(headerBuffer.get(), headerBuffer.capacity()), baton)
        .then([headerBuffer = std::move(headerBuffer), this, baton]() mutable {
            if (isIngress())
                MessageHooks::onHeaderReceived(*this, headerBuffer.get(), kHeaderSize);

            const auto msgLen = size_t(MSGHEADER::View(headerBuffer.get()).getMessageLength());

            const size_t maxMessageSize = isPreauthIngress()
                ? static_cast<size_t>(gPreAuthMaximumMessageSizeBytes.loadRelaxed())
                : MaxMessageSizeBytes;
            if (msgLen < kHeaderSize || msgLen > maxMessageSize) {
                StringBuilder sb;
                sb << "recv(): message msgLen " << msgLen << " is invalid. " << "Min "
                   << kHeaderSize << " Max: " << maxMessageSize;
                const auto str = sb.str();
                LOGV2_DEBUG(4615638,
                            getMessageSizeErrorLogSeverityLevel(),
                            "recv(): message msgLen is invalid.",
                            "msgLen"_attr = msgLen,
                            "min"_attr = kHeaderSize,
                            "max"_attr = maxMessageSize);
                if (isPreauthIngress()) {
                    totalMessageSizeErrorsPreAuth.increment();
                } else {
                    totalMessageSizeErrorsPostAuth.increment();
                }

                return Future<Message>::makeReady(Status(ErrorCodes::ProtocolError, str));
            }

            auto connectionType = isIngress() ? NetworkCounter::ConnectionType::kIngress
                                              : NetworkCounter::ConnectionType::kEgress;
            if (msgLen == kHeaderSize) {
                // This probably isn't a real case since all (current) messages have bodies.
                globalNetworkCounter().hitPhysicalIn(
                    connectionType, msgLen, getConnectionPurpose(this));
                return Future<Message>::makeReady(Message(std::move(headerBuffer)));
            }

            auto buffer = SharedBuffer::allocate(msgLen);
            memcpy(buffer.get(), headerBuffer.get(), kHeaderSize);

            MsgData::View msgView(buffer.get());
            return read(asio::buffer(msgView.data(), msgView.dataLen()), baton)
                .then([this, buffer = std::move(buffer), connectionType, msgLen]() mutable {
                    globalNetworkCounter().hitPhysicalIn(
                        connectionType, msgLen, getConnectionPurpose(this));
                    return Message(std::move(buffer));
                });
        })
        .onCompletion([this](StatusWith<Message> swMessage) {
            _asyncOpState.complete();
            return swMessage;
        });
}

template <typename MutableBufferSequence>
Future<void> CommonAsioSession::read(const MutableBufferSequence& buffers,
                                     const BatonHandle& baton) {
#ifdef MONGO_CONFIG_SSL
    if (_sslSocket) {
        // Reading through the stream consumes what the handshake left buffered in it.
        _sslMayHoldUnreadData = false;
        return opportunisticRead(*_sslSocket, buffers, baton);
    } else if (!_ranHandshake) {
        invariant(buffers.size() >= sizeof(MSGHEADER::Value));

        return readUnencrypted(buffers, baton)
            .then([this, buffers]() mutable {
                _ranHandshake = true;
                return maybeHandshakeSSLForIngress(buffers);
            })
            .then([this, buffers, baton](bool needsRead) mutable {
                if (needsRead) {
                    return read(buffers, baton);
                } else {
                    return Future<void>::makeReady();
                }
            });
    }
#endif
    return readUnencrypted(buffers, baton);
}

template <typename MutableBufferSequence>
Future<void> CommonAsioSession::readUnencrypted(const MutableBufferSequence& buffers,
                                                const BatonHandle& baton) {
    const size_t copied = asio::buffer_copy(buffers, asio::buffer(_readAheadBytes));
    _readAheadBytes.erase(_readAheadBytes.begin(), _readAheadBytes.begin() + copied);
    if (copied != 0 && _readAheadBytes.empty()) {
        // Release the memory, so that the session doesn't hold onto it for its lifetime.
        _readAheadBytes.shrink_to_fit();
    }
    if (copied == buffers.size()) {
        return Future<void>::makeReady();
    }
    MutableBufferSequence rest = buffers;
    rest += copied;
    return opportunisticRead(_socket, rest, baton);
}

template <typename ConstBufferSequence>
Future<void> CommonAsioSession::write(const ConstBufferSequence& buffers,
                                      const BatonHandle& baton) {
#ifdef MONGO_CONFIG_SSL
    _ranHandshake = true;
    if (_sslSocket) {
#ifdef __linux__
        // We do some trickery in asio (see moreToSend), which appears to work well on linux,
        // but fails on other platforms.
        return opportunisticWrite(*_sslSocket, buffers, baton);
#else
        if (_blockingMode == async) {
            // Opportunistic writes are broken for async egress SSL (switching between blocking
            // and non-blocking mode corrupts the TLS exchange).
            return asio::async_write(*_sslSocket, buffers, UseFuture{}).ignoreValue();
        } else {
            return opportunisticWrite(*_sslSocket, buffers, baton);
        }
#endif
    }
#endif  // MONGO_CONFIG_SSL
    return opportunisticWrite(_socket, buffers, baton);
}

template <typename Stream, typename MutableBufferSequence>
Future<void> CommonAsioSession::opportunisticRead(Stream& stream,
                                                  const MutableBufferSequence& buffers,
                                                  const BatonHandle& baton) {
    std::error_code ec;
    size_t size;

    asioTransportLayerBlockBeforeOpportunisticRead.pauseWhileSet();

    if (MONGO_unlikely(asioTransportLayerShortOpportunisticReadWrite.shouldFail()) &&
        _blockingMode == async) {
        asio::mutable_buffer localBuffer = buffers;

        if (buffers.size()) {
            localBuffer = asio::mutable_buffer(buffers.data(), 1);
        }

        size = readFromStream(stream, localBuffer, ec);

        if (!ec && buffers.size() > 1) {
            ec = asio::error::would_block;
        }
    } else {
        size = readFromStream(stream, buffers, ec);
    }

    if (((ec == asio::error::would_block) || (ec == asio::error::try_again)) &&
        (_blockingMode == async)) {
        // asio::read is a loop internally, so some of buffers may have been read into already.
        // So we need to adjust the buffers passed into async_read to be offset by size, if
        // size is > 0.
        MutableBufferSequence asyncBuffers(buffers);
        if (size > 0) {
            asyncBuffers += size;
        }

        std::lock_guard lk(_asyncOpMutex);
        if (_asyncOpState.isCanceled())
            return makeCanceledStatus();
        if (auto networkingBaton = baton ? baton->networking() : nullptr;
            networkingBaton && networkingBaton->canWait()) {
            asioTransportLayerBlockBeforeAddSession.pauseWhileSet();
            return networkingBaton->addSession(*this, NetworkingBaton::Type::In)
                .onError([](Status error) {
                    if (ErrorCodes::isShutdownError(error)) {
                        // If the baton has detached, it will cancel its polling. We catch that
                        // error here and return Status::OK so that we invoke
                        // opportunisticRead() again and switch to asio::async_read() below.
                        return Status::OK();
                    }

                    return error;
                })
                .then([&stream, asyncBuffers, baton, this] {
                    return opportunisticRead(stream, asyncBuffers, baton);
                });
        }

        return asio::async_read(stream, asyncBuffers, UseFuture{}).ignoreValue();
    } else {
        return futurize(ec);
    }
}

template <typename Stream, typename ConstBufferSequence>
Future<void> CommonAsioSession::opportunisticWrite(Stream& stream,
                                                   const ConstBufferSequence& buffers,
                                                   const BatonHandle& baton) {
    std::error_code ec;
    std::size_t size;

    if (MONGO_unlikely(asioTransportLayerShortOpportunisticReadWrite.shouldFail()) &&
        _blockingMode == async) {
        asio::const_buffer localBuffer = buffers;

        if (buffers.size()) {
            localBuffer = asio::const_buffer(buffers.data(), 1);
        }

        size = writeToStream(stream, localBuffer, ec);
        if (!ec && buffers.size() > 1) {
            ec = asio::error::would_block;
        }
    } else {
        size = writeToStream(stream, buffers, ec);
    }

    if (((ec == asio::error::would_block) || (ec == asio::error::try_again)) &&
        (_blockingMode == async)) {

        // asio::write is a loop internally, so some of buffers may have been read into already.
        // So we need to adjust the buffers passed into async_write to be offset by size, if
        // size is > 0.
        ConstBufferSequence asyncBuffers(buffers);
        if (size > 0) {
            asyncBuffers += size;
        }

        if (auto more = moreToSend(stream, asyncBuffers, baton)) {
            return std::move(*more);
        }

        std::lock_guard lk(_asyncOpMutex);
        if (_asyncOpState.isCanceled())
            return makeCanceledStatus();
        if (auto networkingBaton = baton ? baton->networking() : nullptr;
            networkingBaton && networkingBaton->canWait()) {
            asioTransportLayerBlockBeforeAddSession.pauseWhileSet();
            return networkingBaton->addSession(*this, NetworkingBaton::Type::Out)
                .onError([](Status error) {
                    if (ErrorCodes::isShutdownError(error)) {
                        // If the baton has detached, it will cancel its polling. We catch that
                        // error here and return Status::OK so that we invoke
                        // opportunisticWrite() again and switch to asio::async_write() below.
                        return Status::OK();
                    }

                    return error;
                })
                .then([&stream, asyncBuffers, baton, this] {
                    return opportunisticWrite(stream, asyncBuffers, baton);
                });
        }

        return asio::async_write(stream, asyncBuffers, UseFuture{}).ignoreValue();
    } else {
        return futurize(ec);
    }
}

#ifdef MONGO_CONFIG_SSL
namespace {

bool isUnixDomainSocketAddr(const HostAndPort& addr) {
#ifndef _WIN32
    return isUnixDomainSocket(addr.host());
#else
    (void)addr;
    return false;
#endif
}

}  // namespace

StatusWith<bool> CommonAsioSession::clientSentSSLRequest(std::string_view msgHeader) {
    invariant(msgHeader.size() >= sizeof(MSGHEADER::Value));
    // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage) length is checked on previous line
    MSGHEADER::ConstView headerView(msgHeader.data());

    // Skip TLS for the unix proxy socket. That hop is local and trusted, and a plaintext
    // connection there must not trip the requireSSL check below.
    if (isConnectedToProxyUnixSocket()) {
        const auto proxyResponseTo = headerView.getResponseToMsgId();
        if (proxyResponseTo != 0 && proxyResponseTo != -1) {
            return Status(ErrorCodes::SSLHandshakeFailed,
                          "TLS hello received on proxy protocol unix socket");
        }
        return false;
    }

    if (checkForHTTPRequest(msgHeader)) {
        return false;
    }

    // A client on the server's own unix domain socket may speak TLS or plaintext regardless of
    // the server's TLS mode.
    const bool isUnixDomainSockConn = isUnixDomainSocketAddr(local());

    if (maybeProxyProtocolHeader(msgHeader)) {
        // Neither a raw mongorpc message nor a TLS ClientHello looks like a proxy header.
        return Status(ErrorCodes::OperationFailed,
                      "ProxyProtocol message detected on mongorpc port");
    }

    // Taken from the old mongo/util/net/sock.cpp so TLS and plaintext can share a port.
    // The first message's responseTo is 0 or -1. Anything else is either garbage or a TLS
    // ClientHello, which the handshake then accepts or rejects.
    const auto responseTo = headerView.getResponseToMsgId();
    if (responseTo != 0 && responseTo != -1) {
        return true;
    }

    if (_tl->sslMode() == SSLParams::SSLMode_requireSSL) {
        if (isUnixDomainSockConn) {
            LOGV2_DEBUG(11772800,
                        1,
                        "Allowing no-TLS ingress connection on Unix Domain socket with SSL mode "
                        "set to 'required'",
                        "connectionId"_attr = id(),
                        "local"_attr = local(),
                        "remote"_attr = remote());
            return false;
        }
        return Status(ErrorCodes::SSLHandshakeFailed,
                      "The server is configured to only allow SSL connections");
    }

    // Plaintext on a unix domain socket is expected in every TLS mode, so skip the log.
    if (!sslGlobalParams.disableNonSSLConnectionLogging &&
        _tl->sslMode() == SSLParams::SSLMode_preferSSL && !isUnixDomainSockConn) {
        LOGV2(23838,
              "SSL mode is set to 'preferred' and connection to remote is not using SSL.",
              "connectionId"_attr = id(),
              "remote"_attr = remote());
    }
    return false;
}

Status CommonAsioSession::beginIngressSSL() {
    if (!_sslContext->ingress) {
        return Status(ErrorCodes::SSLHandshakeFailed,
                      "SSL handshake received but server is started without SSL support");
    }
    {
        std::lock_guard lg(_sslSocketLock);
        _sslSocket.emplace(std::move(_socket), *_sslContext->ingress, "");
    }
    IngressHandshakeMetrics::get(*this).onTLSHandshakeStarted(
        getGlobalServiceContext()->getTickSource());
    return Status::OK();
}

Future<void> CommonAsioSession::completeIngressSSLHandshake() {
    if (_sslSocket->get_sni()) {
        auto sniName = _sslSocket->get_sni().value();
        LOGV2_DEBUG(4908000, 2, "Client connected with SNI extension", "sniName"_attr = sniName);
    } else {
        LOGV2_DEBUG(4908001, 2, "Client connected without SNI extension");
    }
    IngressHandshakeMetrics::get(*this).onTLSHandshakeCompleted();

    auto anchor = shared_from_this();
    auto sslPeerInfo = SSLPeerInfo::forSession(anchor);
    if (!sslPeerInfo) {
        return getSSLManager()
            ->parseAndValidatePeerCertificate(
                _sslSocket->native_handle(), _sslSocket->get_sni(), "", _remote, nullptr)
            .then([anchor](SSLPeerInfo info) {
                auto& peerInfo = SSLPeerInfo::forSession(anchor);
                tassert(10355700, "SSLPeerInfo is not empty during ingress handshake", !peerInfo);
                peerInfo = std::make_shared<SSLPeerInfo>(info);
            });
    }
    return Future<void>::makeReady();
}

template <typename Handshake>
Future<bool> CommonAsioSession::classifyAndHandshakeSSL(std::string_view msgHeader,
                                                        Handshake&& handshake) {
    auto isSSL = clientSentSSLRequest(msgHeader);
    if (!isSSL.isOK()) {
        return Future<bool>::makeReady(isSSL.getStatus());
    }
    if (!isSSL.getValue()) {
        return Future<bool>::makeReady(false);
    }

    auto begun = beginIngressSSL();
    if (!begun.isOK()) {
        return Future<bool>::makeReady(begun);
    }
    return std::forward<Handshake>(handshake)(*_sslSocket)
        .then([this](size_t) { return completeIngressSSLHandshake(); })
        .then([] { return true; });
}

template <typename MutableBufferSequence>
Future<bool> CommonAsioSession::maybeHandshakeSSLForIngress(const MutableBufferSequence& buffer) {
    invariant(buffer.size() >= sizeof(MSGHEADER::Value));
    const auto bytes = std::string_view(static_cast<const char*>(buffer.data()), buffer.size());
    // False leaves the plaintext message in `buffer` for the caller. True tells read() to pull the
    // real message: the handshake consumed `buffer` as a ClientHello.
    return classifyAndHandshakeSSL(bytes, [&](auto& sslSocket) -> Future<size_t> {
        // `buffer` holds the first bytes received after any PROXY protocol header, which
        // `readUnencrypted()` might have taken from `_readAheadBytes`. Whatever remains of
        // `_readAheadBytes` was received next. So the ClientHello begins in `buffer`, and might
        // continue into `_readAheadBytes`.
        const std::array<asio::const_buffer, 2> initial{asio::buffer(buffer),
                                                        asio::buffer(_readAheadBytes)};
        if (_blockingMode == sync) {
            std::error_code ec;
            sslSocket.handshake(asio::ssl::stream_base::server, initial, ec);
            _readAheadBytes = std::vector<char>{};  // release the memory
            return futurize(ec, asio::buffer_size(initial));
        }
        return sslSocket.async_handshake(asio::ssl::stream_base::server, initial, UseFuture{})
            .onCompletion([this](StatusWith<size_t> consumed) {
                _readAheadBytes = std::vector<char>{};  // release the memory
                return consumed;
            });
    });
}
#endif  // MONGO_CONFIG_SSL

template <typename Buffer>
bool CommonAsioSession::checkForHTTPRequest(const Buffer& buffers) {
    invariant(buffers.size() >= 4);
    const std::string_view bufferAsStr(static_cast<const char*>(buffers.data()), 4);
    return (bufferAsStr == "GET "sv);
}

bool CommonAsioSession::isExemptedByCIDRList(const CIDRList& exemptions) const {
    // With SECL, neither the proxy's address nor the proxied source exempts a proxied
    // session. Only accepting it on the priority proxy interface gives it priority treatment.
    if (_tl->isSeclEnabled() &&
        (isConnectedToLoadBalancerPort() || isConnectedToProxyUnixSocket())) {
        return false;
    }
    return transport::util::isExemptedByCIDRList(
        getProxiedSrcRemoteAddr(), localAddr(), exemptions);
}

std::shared_ptr<CommonAsioSession> CommonAsioSession::sharedThis() {
    return std::static_pointer_cast<CommonAsioSession>(shared_from_this());
}

}  // namespace mongo::transport
