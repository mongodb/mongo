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
     * Reads and applies a PROXY protocol header as its bytes arrive. The socket must be associated
     * with a running `io_context`, and continuations run there. On failure, the session is ended.
     * An implementation must ensure that `*this` is not destroyed before the returned future is
     * ready.
     */
    virtual Future<void> sourceProxyProtocolHeader() = 0;

    /**
     * Re-associates the socket with `ioContext`. There must be no outstanding operations on the
     * socket, and the session must not have been used for IO other than PROXY header parsing.
     * The purpose of `moveSocketTo` is to move accepted sockets out of the acceptor reactor and
     * into the ingress reactor after PROXY header parsing is complete.
     * See the comment above `_ingressReactor` in `asio_transport_layer.h`.
     */
    virtual void moveSocketTo(asio::io_context& ioContext) = 0;
};

}  // namespace mongo::transport
