// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/config.h"
#include "mongo/transport/asio/asio_session.h"
#include "mongo/transport/asio/asio_transport_layer.h"
#include "mongo/transport/baton.h"
#include "mongo/util/modules.h"

#include <chrono>
#include <cstddef>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include <asio.hpp>

#ifdef MONGO_CONFIG_SSL
#include "mongo/util/net/ssl.hpp"
#endif

namespace mongo::transport {

struct ParserResults;

/**
 * Provides common functionality between AsyncAsioSession and SyncAsioSession.
 *
 * NOTE: This functionality is currently provided by inheritance, but composition might be a
 * preferred approach after more refactoring.
 */
class [[MONGO_MOD_NEEDS_REPLACEMENT]] CommonAsioSession : public AsioSession {
public:
    /**
     * If the socket is disconnected while any of these options are being set, this constructor
     * may throw, but it is guaranteed to throw a mongo DBException.
     */
    CommonAsioSession(AsioTransportLayer* tl,
                      GenericSocket socket,
                      bool isIngressSession,
                      Endpoint endpoint = Endpoint(),
                      std::shared_ptr<const SSLConnectionContext> transientSSLContext = nullptr);

    CommonAsioSession(const CommonAsioSession&) = delete;
    CommonAsioSession& operator=(const CommonAsioSession&) = delete;

    TransportLayer* getTransportLayer() const override {
        return _tl;
    }

    const HostAndPort& remote() const override {
        return _remote;
    }

    const HostAndPort& local() const override {
        return _local;
    }

    const HostAndPort& getSourceRemoteEndpoint() const override {
        if (_proxiedSrcEndpoint) {
            return _proxiedSrcEndpoint.value();
        }

        return remote();
    }

    boost::optional<const HostAndPort&> getProxiedDstEndpoint() const override {
        if (_proxiedDstEndpoint) {
            return _proxiedDstEndpoint.value();
        }

        return boost::none;
    }

    const SockAddr& remoteAddr() const {
        return _remoteAddr;
    }

    const SockAddr& getProxiedSrcRemoteAddr() const {
        if (_proxiedSrcRemoteAddr) {
            return *_proxiedSrcRemoteAddr;
        }

        return _remoteAddr;
    }

    const SockAddr& localAddr() const {
        return _localAddr;
    }

    void appendToBSON(BSONObjBuilder& bb) const override {
        bb.append("remote", _remote.toString());
        bb.append("local", _local.toString());
    }

    void end() override;

    StatusWith<Message> sourceMessage() override;

    Future<Message> asyncSourceMessage(const BatonHandle& baton = nullptr) override;

    Status waitForData() override;

    Future<void> asyncWaitForData() override;

    Status sinkMessage(Message message) override;

    Future<void> asyncSinkMessage(Message message, const BatonHandle& baton = nullptr) override;

    void cancelAsyncOperations(const BatonHandle& baton = nullptr) override;

    void setTimeout(boost::optional<Milliseconds> timeout) override;

    bool isConnected() override;

    bool waitForPeerDisconnectUntil(Date_t deadline) override;

    Status validateProxyUnixSocketPeerPermissions() override;


    bool bindsToOperationState() const override {
        return isLoadBalancerPeer();
    }

#ifdef MONGO_CONFIG_SSL
    const SSLConfiguration* getSSLConfiguration() const override;
#endif

protected:
#ifdef MONGO_CONFIG_SSL
    const std::shared_ptr<SSLManagerInterface>& getSSLManager() const;
    /** Constructs a SSL socket required to initiate SSL handshake for egress connections. */
    Status buildSSLSocket(const HostAndPort& target) override;
    Future<void> handshakeSSLForEgress(const HostAndPort& target) override;
#endif

    GenericSocket& getSocket() override;
    ExecutorFuture<void> pollForProxyProtocolHeader(const ReactorHandle& reactor) override;
    Future<void> sourceProxyProtocolHeader(
        std::chrono::steady_clock::time_point establishmentDeadline) override;
    /**
     * Reads from the socket into `_readAheadBytes`, which holds all the bytes received so far,
     * until `_readAheadBytes` begins with a complete PROXY protocol header of at most
     * `maxHeaderSize` bytes.
     * Fails if the header is invalid, or if it hasn't been received by `deadline`.
     */
    Future<ParserResults> readProxyProtocolHeader(size_t maxHeaderSize,
                                                  std::chrono::steady_clock::time_point deadline);
    Future<void> doSessionEstablishment(
        std::chrono::steady_clock::time_point establishmentDeadline) override;
    void cancelEstablishment() override;
    void moveSocketTo(const asio::any_io_executor& executor) override;
    /** Sets `_establishmentFinished`. Must run on the socket's executor. */
    void markEstablishmentFinished();
    /** Sets internal state according to the values in a successfully parsed PROXY header. */
    void applyProxyParseResults(const ParserResults& results);
    /** Largest proxy protocol header accepted on this session's port. */
    size_t proxyProtocolMaxHeaderSize() const;
    /** Logs a failed proxy protocol header, ends the session, and returns `s`. */
    Status handleProxyProtocolError(Status s);

    const RestrictionEnvironment& getAuthEnvironment() const override {
        return _restrictionEnvironment;
    }

    /**
     * Provides the means to track and cancel async I/O operations scheduled through `Session`.
     * Any I/O operation goes through the following steps:
     * - `start()`: changes the state from `kNotStarted` to `kRunning`.
     * - Before scheduling the async operation, checks for cancellation through `isCanceled()`.
     * - `complete()`: clears the state, and prepares the session for future operations.
     *
     * This class is thread-safe.
     */
    class AsyncOperationState {
    public:
        void start() {
            const auto prev = _state.swap(State::kRunning);
            invariant(prev == State::kNotStarted, "Another operation was in progress");
        }

        bool isCanceled() const {
            return _state.load() == State::kCanceled;
        }

        void complete() {
            const auto prev = _state.swap(State::kNotStarted);
            invariant(prev != State::kNotStarted, "No operation was running");
        }

        /**
         * Instructs an active operation to cancel (if there is any). Otherwise, it does nothing.
         * Cancellation is non-blocking and `cancel()` doesn't block for completion of ongoing
         * operations.
         */
        void cancel() {
            auto expected = State::kRunning;
            _state.compareAndSwap(&expected, State::kCanceled);
        }

    private:
        /**
         * State transition diagram:
         * -+-> [kNotStarted] --> [kRunning] --> [kCanceled]
         *  |                          |              |
         *  +--------------------------+--------------+
         */
        enum class State { kNotStarted, kRunning, kCanceled };
        Atomic<State> _state{State::kNotStarted};
    };

    Future<Message> sourceMessageImpl(const BatonHandle& baton = nullptr);
    Future<void> sinkMessageImpl(Message message, const BatonHandle& baton = nullptr);

    template <typename MutableBufferSequence>
    Future<void> read(const MutableBufferSequence& buffers, const BatonHandle& baton = nullptr);

    /** Returns true if there is local data buffered that would preclude waiting on the socket. */
    bool isDataBuffered() const {
#ifdef MONGO_CONFIG_SSL
        if (_sslMayHoldUnreadData) {
            return true;
        }
#endif
        return !_readAheadBytes.empty();
    }

    /**
     * Fills `buffers` from `_readAheadBytes` first, if any, and then from `_socket`.
     * Used for reads that are not (yet) encrypted.
     * If there is no data remaining in `_readAheadBytes`, then `readUnencrypted` forwards to
     * `opportunisiticRead`, which might use `baton`.
     */
    template <typename MutableBufferSequence>
    Future<void> readUnencrypted(const MutableBufferSequence& buffers,
                                 const BatonHandle& baton = nullptr);

    template <typename ConstBufferSequence>
    Future<void> write(const ConstBufferSequence& buffers, const BatonHandle& baton = nullptr);

    template <typename Stream, typename MutableBufferSequence>
    Future<void> opportunisticRead(Stream& stream,
                                   const MutableBufferSequence& buffers,
                                   const BatonHandle& baton = nullptr);

    /**
     * moreToSend checks the ssl socket after an opportunisticWrite.  If there are still bytes to
     * send, we manually send them off the underlying socket.  Then we hook that up with a future
     * that gets us back to sending from the ssl side.
     *
     * There are two variants because we call opportunisticWrite on generic sockets and ssl sockets.
     * The generic socket impl never has more to send (because it doesn't have an inner socket it
     * needs to keep sending).
     */
    template <typename ConstBufferSequence>
    boost::optional<Future<void>> moreToSend(GenericSocket& socket,
                                             const ConstBufferSequence& buffers,
                                             const BatonHandle& baton) {
        return boost::none;
    }

#ifdef MONGO_CONFIG_SSL
    template <typename ConstBufferSequence>
    boost::optional<Future<void>> moreToSend(asio::ssl::stream<GenericSocket>& socket,
                                             const ConstBufferSequence& buffers,
                                             const BatonHandle& baton) {
        if (_sslSocket->getCoreOutputBuffer().size()) {
            return opportunisticWrite(getSocket(), _sslSocket->getCoreOutputBuffer(), baton)
                .then([this, &socket, buffers, baton] {
                    return opportunisticWrite(socket, buffers, baton);
                });
        }

        return boost::none;
    }
#endif

    template <typename Stream, typename ConstBufferSequence>
    Future<void> opportunisticWrite(Stream& stream,
                                    const ConstBufferSequence& buffers,
                                    const BatonHandle& baton = nullptr);

#ifdef MONGO_CONFIG_SSL
    /**
     * Decides whether the first ingress bytes are plaintext or a TLS ClientHello, and applies the
     * requireSSL / preferSSL / proxy / HTTP policy. Does not read or write on the network socket.
     * Returns an error when an invalid message is detected (for example, a plaintext request when
     * the server is configured to require SSL).
     */
    StatusWith<bool> clientSentSSLRequest(std::string_view msgHeader);

    /** Builds the ingress ssl::stream and records the handshake start. */
    Status beginIngressSSL();

    /**
     * SNI logging, handshake metrics, and peer-certificate validation after a successful handshake.
     */
    Future<void> completeIngressSSLHandshake();

    /**
     * Classifies `msgHeader`, the first ingress bytes, and runs the ingress TLS handshake when they
     * are a ClientHello. `handshake` is `Future<size_t>(SslStream&)`, is called with `*_sslSocket`,
     * and must use the same already-read bytes that `msgHeader` refers to.
     * Resolves to true when TLS ran.
     */
    template <typename Handshake>
    Future<bool> classifyAndHandshakeSSL(std::string_view msgHeader, Handshake&& handshake);

    /**
     * `buffer` already holds the first message bytes. Returns true when TLS consumed them and the
     * caller must read the message again. Dispatches to the sync or async handshake based on the
     * session's blocking mode.
     */
    template <typename MutableBufferSequence>
    Future<bool> maybeHandshakeSSLForIngress(const MutableBufferSequence& buffer);
#endif

    template <typename Buffer>
    bool checkForHTTPRequest(const Buffer& buffers);

    bool isExemptedByCIDRList(const CIDRList& exemptions) const override;

    /**
     * Returns a shared pointer to `this`, intended to be used to ensure that the lifetime of this
     * object extends beyond the invocation of any callbacks that refer to it.
     */
    std::shared_ptr<CommonAsioSession> sharedThis();

    enum BlockingMode {
        unknown,
        sync,
        async,
    };

    BlockingMode _blockingMode = unknown;

    HostAndPort _remote;
    HostAndPort _local;

    SockAddr _remoteAddr;
    SockAddr _localAddr;

    RestrictionEnvironment _restrictionEnvironment;

    boost::optional<Milliseconds> _configuredTimeout;
    boost::optional<Milliseconds> _socketTimeout;

    GenericSocket _socket;
    // Bytes that were read from `_socket` but not yet consumed. While a PROXY protocol header is
    // being read, `_readAheadBytes` is the header received so far. Afterward, it's whatever
    // followed the header in the reads that received it. Subsequently, `_readAheadBytes` is
    // consumed before anything else is read from the socket: by the TLS handshake, or by
    // `readUnencrypted()`.
    std::vector<char> _readAheadBytes;
#ifdef MONGO_CONFIG_SSL
    boost::optional<asio::ssl::stream<decltype(_socket)>> _sslSocket;
    bool _ranHandshake = false;
    // SSL handshake may have read the first message into `_sslSocket`, where waiting for the socket
    // to be readable cannot see it. Cleared by the first read through `_sslSocket`.
    bool _sslMayHoldUnreadData = false;
    std::shared_ptr<const SSLConnectionContext> _sslContext;
#endif

    /**
     * Synchronizes construction of _sslSocket in the ingress TLS handshake and access of
     * _sslSocket during shutdown in end(). Without synchronization, end() can operate on _socket
     * while its ownership is being passed to _sslSocket.
     * TODO (SERVER-83933) Remove this mutex after SSL handshake logic is moved to occur before
     * concurrent accesses can occur.
     */
    std::mutex _sslSocketLock{};
    // Set under `_sslSocketLock` when doSessionEstablishment() completes, successfully or not.
    // Afterward, cancelEstablishment() does nothing.
    bool _establishmentFinished = false;

    AsioTransportLayer* const _tl;


    boost::optional<HostAndPort> _proxiedSrcEndpoint;
    boost::optional<HostAndPort> _proxiedDstEndpoint;

    boost::optional<SockAddr> _proxiedSrcRemoteAddr;

    AsyncOperationState _asyncOpState;

    /**
     * Strictly orders the start and cancellation of asynchronous operations:
     * - Holding the mutex while starting asynchronous operations (e.g., adding the session to the
     *   networking baton) ensures cancellation either happens before or after scheduling of the
     *   operation.
     * - Holding the mutex while canceling asynchronous operations guarantees no operation can start
     *   while cancellation is in progress.
     *
     * Opportunistic read and write are implemented as recursive future continuations, so we may
     * recursively acquire the mutex when the future is readied inline.
     */
    std::recursive_mutex _asyncOpMutex;  // NOLINT
};

/**
 * This is an AsioSession which is intended to only use the `asyncSourceMessage`,
 * `asyncSinkMessage`, and `asyncWaitForData` subset of the Session's read/write/wait interface.
 * Usage of non async counterparts of these functions causes an invariant to be triggered.
 *
 * NOTE: Longer-term the intention of the split between Sync and Async implementations is to firstly
 * have two cleaner implementations instead of one implementation that supports both modes of
 * operation, and secondly to reduce the size of the read/write/wait Session interface into a
 * generic future-returning interface, where the readiness of those futures depends on the
 * implementing subclass. At the moment, the distinction between the classes is limited to which
 * functions are allowed to be called.
 */
class AsyncAsioSession : public CommonAsioSession {
public:
    using CommonAsioSession::CommonAsioSession;

    ~AsyncAsioSession() override {
        end();
    }

protected:
    void ensureSync() override;
    void ensureAsync() override;
};

/**
 * This is an AsioSession which is intended to only use the `sourceMessage`, `sinkMessage`, and
 * `waitForData` subset of the Session's read/write/wait interface. Usage of async counterparts of
 * these functions causes an invariant to be triggered.
 *
 * NOTE: See AsyncAsioSession's note explaining the current state and purpose of the separation.
 */
class SyncAsioSession : public CommonAsioSession {
public:
    using CommonAsioSession::CommonAsioSession;

    ~SyncAsioSession() override {
        end();
    }

protected:
    void ensureSync() override;
    void ensureAsync() override;
};

}  // namespace mongo::transport
