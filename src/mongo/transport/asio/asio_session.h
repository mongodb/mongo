// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/system_error.h"
#include "mongo/config.h"
#include "mongo/transport/asio/asio_transport_layer.h"
#include "mongo/transport/asio/asio_utils.h"
#include "mongo/transport/session.h"
#include "mongo/transport/transport_layer.h"
#include "mongo/util/demangle.h"
#include "mongo/util/fail_point.h"

#include <chrono>

namespace mongo::transport {

extern FailPoint asioTransportLayerShortOpportunisticReadWrite;
extern FailPoint asioTransportLayerSessionPauseBeforeSetSocketOption;

template <typename SuccessValue>
auto futurize(const std::error_code& ec, SuccessValue&& successValue) {
    using T = std::decay_t<SuccessValue>;
    if (MONGO_unlikely(ec)) {
        static StaticImmortal memo = fmt::format("futurize<{}>", demangleName(typeid(T)));
        return Future<T>::makeReady(errorCodeToStatus(ec, *memo));
    }
    return Future<T>::makeReady(std::forward<SuccessValue>(successValue));
}

inline Future<void> futurize(const std::error_code& ec) {
    using Result = Future<void>;
    if (MONGO_unlikely(ec)) {
        return Result::makeReady(errorCodeToStatus(ec, "futurize"));
    }
    return Result::makeReady();
}

/**
 * Extends the interface of transport::Session to include any ASIO-specific functionality. The
 * intention of this class is to expose any ASIO-specific information necessary to systems outside
 * of the transport layer, separate from other implementation details.
 */
class AsioSession : public Session {
public:
    using GenericSocket = asio::generic::stream_protocol::socket;
    using Endpoint = asio::generic::stream_protocol::endpoint;

protected:
    friend class AsioTransportLayer;
    friend class AsioNetworkingBaton;

    AsioSession(bool isIngress) : Session(isIngress) {}

    /** Notifies the Session that it will be used in a synchronous way. */
    virtual void ensureSync() = 0;

    /** Notifies the Session that it will be used in an asynchronous way. */
    virtual void ensureAsync() = 0;

#ifdef MONGO_CONFIG_SSL
    /** Constructs an SSL socket required to initiate SSL handshake for egress connections. */
    virtual Status buildSSLSocket(const HostAndPort& target) = 0;

    /**
     * Instructs the Session to initiate an SSL handshake. Returns a Future that is emplaced once
     * the handshake is complete, or when some error has arisen.
     */
    virtual Future<void> handshakeSSLForEgress(const HostAndPort& target) = 0;
#endif

    /** Returns the ASIO socket underlying this Session. */
    virtual GenericSocket& getSocket() = 0;

    /**
     * Reads and applies a PROXY protocol header by repeatedly peeking at the socket on `reactor`
     * until a complete header is available. On failure, the session is ended.
     */
    virtual ExecutorFuture<void> pollForProxyProtocolHeader(const ReactorHandle& reactor) = 0;

    /**
     * Reads and applies a PROXY protocol header using the remaining time until
     * `establishmentDeadline`. The socket must be associated with a running `io_context`,
     * and continuations run there. On failure, the session is ended.
     * An implementation must ensure that `*this` is not destroyed before the returned future is
     * ready.
     */
    virtual Future<void> sourceProxyProtocolHeader(
        std::chrono::steady_clock::time_point establishmentDeadline) = 0;

    /**
     * Reads the first message header and, if it is a TLS ClientHello, completes the TLS handshake,
     * using the remaining time until `establishmentDeadline`. Plaintext bytes are kept for
     * the first sourceMessage(). Same socket requirements as sourceProxyProtocolHeader(). On
     * failure, the session is ended.
     *
     * The caller must keep the session alive until the returned future is ready.
     */
    virtual Future<void> doSessionEstablishment(
        std::chrono::steady_clock::time_point establishmentDeadline) = 0;

    /**
     * Cancels the establishment IO pending on the socket, on the socket's executor, so that
     * sourceProxyProtocolHeader() or doSessionEstablishment() fails promptly. Does nothing once
     * doSessionEstablishment() has completed. May be called from any thread.
     */
    virtual void cancelEstablishment() = 0;

    /**
     * Re-associates the socket, and any TLS stream on it, with `executor`. There must be no
     * outstanding operations on the socket, and its blocking mode must not have been set yet, so
     * the session may only have been used for establishment IO (the PROXY header, the first
     * message header, and the TLS handshake). SECL uses it to move an accepted socket to another
     * listener's establishment reactor, and then to the ingress reactor once established.
     * See the comment above `_ingressReactor` in `asio_transport_layer.h`.
     */
    virtual void moveSocketTo(const asio::any_io_executor& executor) = 0;
};

}  // namespace mongo::transport
