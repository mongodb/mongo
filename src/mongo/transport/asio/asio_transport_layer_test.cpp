// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/transport/asio/asio_transport_layer.h"

#include "mongo/client/dbclient_connection.h"
#include "mongo/config.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/logv2/log.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/platform/atomic.h"
#include "mongo/rpc/op_msg.h"
#include "mongo/stdx/thread.h"
#include "mongo/transport/asio/asio_session.h"
#include "mongo/transport/asio/asio_session_impl.h"
#include "mongo/transport/asio/asio_socket_test_util.h"
#include "mongo/transport/asio/asio_tcp_fast_open.h"
#include "mongo/transport/baton.h"
#include "mongo/transport/proxy_protocol_header_parser.h"
#include "mongo/transport/proxy_protocol_test_util.h"
#include "mongo/transport/service_entry_point.h"
#include "mongo/transport/session.h"
#include "mongo/transport/session_manager_common_mock.h"
#include "mongo/transport/test_fixtures.h"
#include "mongo/transport/transport_layer.h"
#include "mongo/transport/transport_layer_manager_impl.h"
#include "mongo/transport/transport_options.h"
#include "mongo/transport/transport_options_gen.h"
#ifndef _WIN32
#include "mongo/transport/unix_domain_socket_test_util.h"
#endif
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/temp_dir.h"
#include "mongo/unittest/thread_assertion_monitor.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/concurrency/notification.h"
#include "mongo/util/concurrency/thread_name.h"
#include "mongo/util/net/cidr.h"
#include "mongo/util/net/sock.h"
#include "mongo/util/net/socket_utils.h"
#include "mongo/util/net/ssl_manager.h"
#include "mongo/util/net/ssl_parameters_gen.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/static_immortal.h"
#include "mongo/util/synchronized_value.h"
#include "mongo/util/time_support.h"
#include "mongo/util/timer.h"
#include "mongo/util/waitable.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <queue>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio.hpp>

#include <fmt/format.h>

#ifdef MONGO_CONFIG_SSL
#include "mongo/util/net/ssl.hpp"
#include "mongo/util/net/ssl_peer_info.h"
#endif

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo::transport {
namespace {
using otel::metrics::MetricNames;

#ifdef _WIN32
using SetsockoptPtr = char*;
#else
using SetsockoptPtr = void*;
#endif

std::string testHostName() {
    return "127.0.0.1";
}

asio::ip::address testHostAddr() {
    return asio::ip::make_address(testHostName());
}

template <typename T>
struct ScopedValueGuard {
public:
    ScopedValueGuard(T& target, T value)
        : _target{target}, _saved{std::exchange(_target, std::move(value))} {}

    ~ScopedValueGuard() {
        _target = std::move(_saved);
    }

private:
    T& _target;
    T _saved;
};

std::string loadFile(std::string filename) try {
    std::ifstream f;
    f.exceptions(f.exceptions() | std::ios::failbit);
    f.open(filename);
    return {std::istreambuf_iterator<char>{f}, std::istreambuf_iterator<char>{}};
} catch (const std::ifstream::failure& ex) {
    auto ec = lastSystemError();
    FAIL(fmt::format("Failed to load file: \"{}\": {}: {}", filename, ex.what(), errorMessage(ec)));
    MONGO_UNREACHABLE;
}

class ConnectionThread {
public:
    explicit ConnectionThread(int port) : ConnectionThread(port, nullptr) {}
    ConnectionThread(int port, std::function<void(ConnectionThread&)> onConnect)
        : _port{port}, _onConnect{std::move(onConnect)}, _thread{[this] {
              _run();
          }} {}

    ~ConnectionThread() {
        LOGV2(6109500, "connection: Tx stop request");
        _stopRequest.set(true);
        _thread.join();
        LOGV2(6109501, "connection: joined");
    }

    void close() {
        _s.close();
    }

    Socket& socket() {
        return _s;
    }

    void wait() {
        LOGV2(7079402, "connection: wait()");
        _ready.get();
        if (_exception) {
            LOGV2(7079403, "connection: wait() rethrowing");
            std::rethrow_exception(_exception);
        }
    }

private:
    void _run() try {
        ASSERT_TRUE(_s.connect(SockAddr::create(testHostName(), _port, AF_INET)));
        LOGV2(6109502, "connected", "port"_attr = _port);
        if (_onConnect)
            _onConnect(*this);
        _ready.set();
        LOGV2(7079404, "connection: await stop request");
        _stopRequest.get();
        LOGV2(6109503, "connection: Rx stop request");
    } catch (...) {
        LOGV2(7079405, "connection: catching exception");
        _exception = std::current_exception();
        _ready.set();
    }

    int _port;
    std::function<void(ConnectionThread&)> _onConnect;
    std::exception_ptr _exception;
    Notification<void> _ready;
    Notification<bool> _stopRequest;
    Socket _s;
    test::JoinThread _thread;  // Appears after the members _run uses.
};

class SyncClient {
public:
    explicit SyncClient(int port) {
        std::error_code ec;
        (void)_sock.connect(asio::ip::tcp::endpoint(testHostAddr(), port), ec);
        ASSERT_FALSE(ec) << errorMessage(ec);
        LOGV2(6109504, "sync client connected");
    }

    std::error_code write(const char* buf, size_t bufSize) {
        std::error_code ec;
        asio::write(_sock, asio::buffer(buf, bufSize), ec);
        return ec;
    }

private:
    asio::io_context _ctx{};
    asio::ip::tcp::socket _sock{_ctx};
};

template <typename AsioWriter>
void ping(AsioWriter& client) {
    OpMsgBuilder builder;
    builder.setBody(BSON("ping" << 1));
    Message msg = builder.finish();
    msg.header().setResponseToMsgId(0);
    msg.header().setId(0);
    OpMsg::appendChecksum(&msg);
    auto ec = client.write(msg.buf(), msg.size());
    ASSERT_FALSE(ec) << errorMessage(ec);
}

/**
 * Returns the current value of a network metric by name.
 * The metricName should be the field name under metrics.network (e.g.,
 * "totalMessageSizeErrorPreAuth").
 */
long long getNetworkMetric(std::string_view metricName) {
    BSONObjBuilder bob;
    globalMetricTreeSet()[ClusterRole::None].appendTo(bob);
    auto obj = bob.obj();
    return obj["metrics"]["network"][metricName].Long();
}

AsioTransportLayer::Options defaultTLAOptions() {
    ServerGlobalParams params;
    params.noUnixSocket = true;
    params.bind_ips = {testHostName()};
    AsioTransportLayer::Options opts(&params);
    opts.port = 0;
    return opts;
}

std::unique_ptr<AsioTransportLayer> makeTLA(std::unique_ptr<SessionManager> sessionManager,
                                            const AsioTransportLayer::Options& options) {
    auto tla = std::make_unique<AsioTransportLayer>(options, std::move(sessionManager));
    ASSERT_OK(tla->setup());
    ASSERT_OK(tla->start());
    return tla;
}

std::unique_ptr<AsioTransportLayer> makeTLA(std::unique_ptr<SessionManager> sessionManager) {
    return makeTLA(std::move(sessionManager), defaultTLAOptions());
}

/**
 * Properly setting up and tearing down the MockSessionManager and AsioTransportLayer is
 * tricky. Most tests can delegate the details to this TestFixture.
 */
class TestFixture {
public:
    TestFixture() : TestFixture(defaultTLAOptions()) {}

    explicit TestFixture(const AsioTransportLayer::Options& options) {
        auto sm = std::make_unique<test::MockSessionManager>();
        _sessionManager = sm.get();
        _tla = makeTLA(std::move(sm), options);
    }

    ~TestFixture() {
        _sessionManager->endAllSessions({});
        _tla->shutdown();
    }

    test::MockSessionManager& sessionManager() {
        return *_sessionManager;
    }

    AsioTransportLayer& tla() {
        return *_tla;
    }

    void setUpHangDuringAcceptingFirstConnection() {
        _hangDuringAcceptTimesEntered = _hangDuringAccept.setMode(FailPoint::alwaysOn);
    }

    void waitForHangDuringAcceptingFirstConnection() {
        _hangDuringAccept.waitForTimesEntered(_hangDuringAcceptTimesEntered + 1);
    }

    void waitForHangDuringAcceptingNextConnection() {
        _hangBeforeAcceptTimesEntered = _hangBeforeAccept.setMode(FailPoint::alwaysOn);
        _hangDuringAccept.setMode(FailPoint::off);
        _hangBeforeAccept.waitForTimesEntered(_hangBeforeAcceptTimesEntered + 1);

        _hangDuringAcceptTimesEntered = _hangDuringAccept.setMode(FailPoint::alwaysOn);
        _hangBeforeAccept.setMode(FailPoint::off);
        _hangDuringAccept.waitForTimesEntered(_hangDuringAcceptTimesEntered + 1);
    }

    void stopHangDuringAcceptingConnection() {
        _hangDuringAccept.setMode(FailPoint::off);
    }

    auto getDiscardedDueToClientDisconnect() {
        BSONObjBuilder bob;
        tla().appendStatsForServerStatus(&bob);
        return bob.obj()["connsDiscardedDueToClientDisconnect"].Long();
    }

    void runTestWithClientDroppingConnectionBeforeServerCreatesSession(
        std::function<void(ConnectionThread&)> closeClientFunc,
        std::function<void(ConnectionThread&)> onConnectFunc = nullptr) {
        WaitableAtomic<int> sessionsCreated;
        sessionManager().setOnStartSession([&](auto&&) {
            sessionsCreated.fetchAndAdd(1);
            sessionsCreated.notifyAll();
        });

        // Temporarily enable `pessimisticConnectivityCheckForAcceptedConnections` for this test.
        const auto oldValue = gPessimisticConnectivityCheckForAcceptedConnections.swap(true);
        ON_BLOCK_EXIT([&] { gPessimisticConnectivityCheckForAcceptedConnections.store(oldValue); });

        const auto discardedBefore = getDiscardedDueToClientDisconnect();

        LOGV2(6109515, "creating test client connection");
        auto& fp = asioTransportLayerHangDuringAcceptCallback;
        auto timesEntered = fp.setMode(FailPoint::alwaysOn);
        ConnectionThread connectThread(tla().listenerMainPort(), onConnectFunc);
        fp.waitForTimesEntered(timesEntered + 1);
        connectThread.wait();

        LOGV2(6109516, "closing test client connection");
        closeClientFunc(connectThread);
        sleepFor(Milliseconds{1});
        fp.setMode(FailPoint::off);

        // Using a second connection as a means to wait for the server to process the closed
        // connection and move on to accept the next connection.
        ConnectionThread dummyConnection(tla().listenerMainPort(), nullptr);
        dummyConnection.wait();
        sessionsCreated.wait(0);

        ASSERT_EQ(sessionsCreated.load(), 1);
        ASSERT_EQ(getDiscardedDueToClientDisconnect() - discardedBefore, 1);
    }

private:
    std::unique_ptr<AsioTransportLayer> _tla;
    test::MockSessionManager* _sessionManager;

    FailPoint& _hangBeforeAccept = asioTransportLayerHangBeforeAcceptCallback;
    FailPoint& _hangDuringAccept = asioTransportLayerHangDuringAcceptCallback;

    FailPoint::EntryCountT _hangBeforeAcceptTimesEntered{0};
    FailPoint::EntryCountT _hangDuringAcceptTimesEntered{0};
};

TEST(AsioTransportLayer, ListenerPortZeroTreatedAsEphemeral) {
    Notification<bool> connected;
    TestFixture tf;
    tf.sessionManager().setOnStartSession([&](auto&&) { connected.set(true); });

    int port = tf.tla().listenerMainPort();
    ASSERT_GT(port, 0);
    LOGV2(6109514, "AsioTransportLayer listening", "port"_attr = port);

    ConnectionThread connectThread(port);
    connected.get();
}

void setNoLinger(ConnectionThread& conn) {
    // Linger timeout = 0 causes a RST packet on close.
    struct linger sl = {1, 0};
    if (setsockopt(conn.socket().rawFD(),
                   SOL_SOCKET,
                   SO_LINGER,
                   reinterpret_cast<SetsockoptPtr>(&sl),
                   sizeof(sl)) != 0) {
        auto err = make_error_code(std::errc{errno});
        LOGV2_ERROR(6276301, "setsockopt", "error"_attr = err.message());
    }
}

#ifdef __linux__

/**
 * Test that the server appropriately handles a client-side socket disconnection, and that the
 * client sends an RST packet when the socket is forcibly closed.
 */
TEST(AsioTransportLayer, TCPResetAfterConnectionIsSilentlySwallowed) {
    TestFixture tf;
    tf.runTestWithClientDroppingConnectionBeforeServerCreatesSession(
        [](ConnectionThread& client) { client.close(); }, &setNoLinger);
}

/**
 * Test that the server doesn't create a session when the client is gracefully closed before
 * accepting.
 */
TEST(AsioTransportLayer, CheckGracefulClientClose) {
    TestFixture tf;
    tf.runTestWithClientDroppingConnectionBeforeServerCreatesSession(
        [](ConnectionThread& client) { client.close(); });
}

TEST(AsioTransportLayer, CheckClientWriteThenGracefulClientClose) {
    TestFixture tf;
    tf.runTestWithClientDroppingConnectionBeforeServerCreatesSession([&](ConnectionThread& client) {
        OpMsgRequest request;
        request.body = BSON("ping" << 1 << "$db"
                                   << "admin");
        auto msg = request.serialize();
        msg.header().setResponseToMsgId(0);
        client.socket().send(msg.buf(), msg.size(), "writing to the socket before closing it");
        client.close();
    });
}

TEST(AsioTransportLayer, CheckClientCloseWithoutShutdown) {
    TestFixture tf;
    tf.runTestWithClientDroppingConnectionBeforeServerCreatesSession(
        [&](ConnectionThread& client) { ::close(client.socket().rawFD()); });
}

TEST(AsioTransportLayer, CheckClientRDWRShutdownWithoutClose) {
    TestFixture tf;
    tf.runTestWithClientDroppingConnectionBeforeServerCreatesSession(
        [&](ConnectionThread& client) { shutdown(client.socket().rawFD(), SHUT_RDWR); });
}

TEST(AsioTransportLayer, CheckClientWRShutdownWithoutClose) {
    TestFixture tf;
    tf.runTestWithClientDroppingConnectionBeforeServerCreatesSession(
        [&](ConnectionThread& client) { shutdown(client.socket().rawFD(), SHUT_WR); });
}

/**
 * isConnected() must report false once the peer has shut down its write side, even when data the
 * peer sent beforehand is still buffered unread on the socket. Detecting the half-close under
 * buffered data requires POLLRDHUP, so this holds on Linux only. (SERVER-131398)
 */
TEST(AsioTransportLayer, IsConnectedFalseWithBufferedDataAfterClientWRShutdown) {
    TestFixture tf;
    Notification<test::SessionThread*> mockSessionCreated;
    tf.sessionManager().setOnStartSession(
        [&](test::SessionThread& st) { mockSessionCreated.set(&st); });

    ConnectionThread connectThread(tf.tla().listenerMainPort());
    connectThread.wait();

    auto session = mockSessionCreated.get()->session();
    ASSERT_TRUE(session->isConnected());

    // Send a byte that the server never reads, then half-close the client side.
    const char testByte = 'x';
    ASSERT_EQ(::send(connectThread.socket().rawFD(), &testByte, sizeof(testByte), 0),
              static_cast<ssize_t>(sizeof(testByte)));
    ASSERT_TRUE(session->isConnected());

    ::shutdown(connectThread.socket().rawFD(), SHUT_WR);

    // The FIN is delivered asynchronously even over loopback, so allow some time for it to arrive.
    const Date_t deadline = Date_t::now() + Seconds{10};
    while (session->isConnected() && Date_t::now() < deadline) {
        sleepFor(Milliseconds{10});
    }
    ASSERT_FALSE(session->isConnected());
}
#endif  // __linux__

TEST(AsioTransportLayer, StopAcceptingSessionsBeforeStart) {
    auto sm = std::make_unique<test::MockSessionManager>();
    auto tla = std::make_unique<AsioTransportLayer>(defaultTLAOptions(), std::move(sm));
    ON_BLOCK_EXIT([&] { tla->shutdown(); });

    ASSERT_OK(tla->setup());
    tla->stopAcceptingSessions();
    ASSERT_OK(tla->start());
}

/**
 * Verifies that calling stopAcceptingSessions() while the listener thread has been spawned but
 * has not yet acquired the transport layer mutex does not cause a deadlock.
 */
void stopDuringListenerStartup(const AsioTransportLayer::Options& options) {
    // Pause the listener thread as it begins running, simulating the race window where
    // shutdown/stopAcceptingSessions can run between thread spawn and _runListener body.
    auto failPoint =
        std::make_unique<FailPointEnableBlock>("asioTransportLayerHangAtListenerStart");

    auto transportLayer =
        std::make_unique<AsioTransportLayer>(options, std::make_unique<test::MockSessionManager>());
    ASSERT_OK(transportLayer->setup());

    // start() spawns the listener thread and CV-waits for it to become "started".
    auto startThread = stdx::thread([&] { ASSERT_OK(transportLayer->start()); });

    // Wait until the listener thread is paused at the failpoint.
    failPoint->wait();

    // Release the failpoint shortly after stopAcceptingSessions() has had time to  set the listener
    // state to kShuttingDown. This is necessary as stopAcceptingSessions cannot exit until the
    // listener has exited, which requires the failpoint to be stopped.
    auto failPointReset = stdx::thread([&] {
        sleepFor(Milliseconds{5});
        failPoint.reset();
    });

    transportLayer->stopAcceptingSessions();

    failPointReset.join();
    startThread.join();
    transportLayer->shutdown();
}

TEST(AsioTransportLayer, StopAcceptingSessionsDuringListenerStartup) {
    stopDuringListenerStartup(defaultTLAOptions());
}

#ifndef _WIN32
/**
 * Test that when unixProxySocketPrefix is set, the transport layer creates proxy Unix domain
 * sockets and they appear in the listener socket backlog queue depths (i.e.
 * getProxyDomainSocketAddrs is used and the listener binds to the expected path).
 */
TEST(AsioTransportLayer, ProxyUnixDomainSockets) {
    UnixDomainSocketTempDir tempDir;
    auto opts = defaultTLAOptions();
    // Use a non-privileged port (>= 1024) so binding succeeds without root.
    opts.priorityPort = 1042;
    opts.unixProxySocketPrefix = tempDir.path().string();

    TestFixture tf(opts);
    const std::string expectedStandardPath =
        makeProxyUnixSockPath(opts.port, opts.unixProxySocketPrefix);
    const std::string expectedPriorityPath =
        makeProxyUnixSockPath(*opts.priorityPort, opts.unixProxySocketPrefix);
    const std::string nonProxyPath = makeProxyUnixSockPath(12345, opts.unixProxySocketPrefix);

    auto& tl = tf.tla();
    const auto depths = tl.getListenerSocketBacklogQueueDepths();
    auto unixSocketCount = std::count_if(
        depths.begin(), depths.end(), [](const auto& p) { return p.first.getType() == AF_UNIX; });
    EXPECT_EQ(unixSocketCount, 2);

    for (const auto& expectedPath : {expectedStandardPath, expectedPriorityPath}) {
        auto it = std::find_if(depths.begin(), depths.end(), [&](const auto& p) {
            return p.first.getType() == AF_UNIX && p.first.getAddr() == expectedPath;
        });
        EXPECT_NE(it, depths.end())
            << "Expected to find proxy Unix socket path \"" << expectedPath
            << "\" in listener socket backlog queue depths (size=" << depths.size() << ")";
    }

    EXPECT_TRUE(tl.isProxyUnixDomainSocket(expectedStandardPath));
    EXPECT_TRUE(tl.isProxyUnixDomainSocket(expectedPriorityPath));
    EXPECT_FALSE(tl.isProxyUnixDomainSocket(nonProxyPath));
}

using proxy_protocol_test_util::kAddrBlockDstPort;
using proxy_protocol_test_util::kAddrBlockDstV4;
using proxy_protocol_test_util::kAddrBlockDstV6;
using proxy_protocol_test_util::kAddrBlockSrcPort;
using proxy_protocol_test_util::kAddrBlockSrcV4;
using proxy_protocol_test_util::kAddrBlockSrcV6;
using proxy_protocol_test_util::makeTestIpv4SocketAddrsValue;
using proxy_protocol_test_util::makeTestIpv6SocketAddrsValue;
using proxy_protocol_test_util::makeTlv;

/** Builds a PROXY v2 header from its version and command byte, family, address block and TLVs. */
std::vector<uint8_t> makeProxyHeader(uint8_t verCmd,
                                     uint8_t family,
                                     const std::vector<uint8_t>& addrBlock,
                                     const std::vector<uint8_t>& tlvs) {
    const size_t addrLen = addrBlock.size() + tlvs.size();
    std::vector<uint8_t> header(kProxyV2Signature.begin(), kProxyV2Signature.end());
    header.push_back(verCmd);
    header.push_back(family);
    proxy_protocol_test_util::appendBigEndian(header, static_cast<uint16_t>(addrLen));
    header.insert(header.end(), addrBlock.begin(), addrBlock.end());
    header.insert(header.end(), tlvs.begin(), tlvs.end());
    return header;
}

/**
 * A NOOP TLV. A header contains one when it has no other TLV, since the parser rejects an empty
 * block.
 */
const auto kNoopTlv = makeTlv(proxy_protocol_test_util::kProxyTlvTypeNoop, {0x00});

/** Whether the header contains the socket addresses TLV. */
enum class SocketAddrsTlvPresence {
    kAbsent,
    kPresent,
};

using enum SocketAddrsTlvMode;
using enum SocketAddrsTlvPresence;

/** Returns `s` with its first letter capitalized, for a test name. */
std::string capitalized(std::string_view s) {
    std::string out(s);
    out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

/**
 * Builds a PROXY v2 header for a connection from 203.0.113.9:5555 to 198.51.100.1:27017. It
 * contains the socket addresses TLV of makeTestIpv4SocketAddrsValue if socketAddrsTlv is kPresent,
 * and a NOOP TLV otherwise.
 */
std::vector<uint8_t> makeProxyHeaderWithSocketAddrs(SocketAddrsTlvPresence socketAddrsTlv) {
    const auto addrBlock = proxy_protocol_test_util::makeAddressBlock(
        kAddrBlockSrcV4, kAddrBlockSrcPort, kAddrBlockDstV4, kAddrBlockDstPort);
    std::vector<uint8_t> tlvs = kNoopTlv;
    if (socketAddrsTlv == kPresent) {
        tlvs = makeTlv(kProxyProtocolTypeSocketAddrs, makeTestIpv4SocketAddrsValue());
    }
    return makeProxyHeader(proxy_protocol_test_util::kProxyV2ProxyCommand,
                           proxy_protocol_details::kTcpOverIpv4,
                           addrBlock,
                           tlvs);
}

/**
 * Builds a PROXY v2 header with the LOCAL command, which has no address block, as the pre-auth
 * process sends for its own connections. It contains the given socket addresses TLV value, if any.
 */
std::vector<uint8_t> makeProxyLocalHeader(const boost::optional<std::vector<uint8_t>>& tlvValue) {
    auto tlvs = kNoopTlv;
    if (tlvValue) {
        const auto tlv = makeTlv(kProxyProtocolTypeSocketAddrs, *tlvValue);
        tlvs.insert(tlvs.end(), tlv.begin(), tlv.end());
    }
    return makeProxyHeader(proxy_protocol_test_util::kProxyV2LocalCommand,
                           proxy_protocol_test_util::kProxyV2UnspecFamily,
                           /*addrBlock=*/{},
                           tlvs);
}

/**
 * Builds a PROXY v2 header for a connection from [2001:db8::9]:5555 to [2001:db8::1]:27017, with
 * the socket addresses TLV for the peer [2001:db8::7]:40000 and the listener [fd00::3]:27018.
 */
std::vector<uint8_t> makeProxyHeaderWithIpv6SocketAddrs() {
    const auto addrBlock = proxy_protocol_test_util::makeAddressBlock(
        kAddrBlockSrcV6, kAddrBlockSrcPort, kAddrBlockDstV6, kAddrBlockDstPort);
    const auto tlv = makeTlv(kProxyProtocolTypeSocketAddrs, makeTestIpv6SocketAddrsValue());
    return makeProxyHeader(proxy_protocol_test_util::kProxyV2ProxyCommand,
                           proxy_protocol_details::kTcpOverIpv6,
                           addrBlock,
                           tlv);
}

/**
 * Starts a session on the proxy unix domain socket of a listener, by sending the given PROXY header
 * from a client. Returns the restriction environment of the session once it is started.
 */
RestrictionEnvironment sendProxyHeaderAndGetAuthEnvironment(const std::vector<uint8_t>& header) {
    UnixDomainSocketTempDir tempDir;
    auto opts = defaultTLAOptions();
    opts.priorityPort = 1043;
    opts.unixProxySocketPrefix = tempDir.path().string();

    TestFixture tf(opts);
    Notification<RestrictionEnvironment> received;
    tf.sessionManager().setOnStartSession([&](test::SessionThread& st) {
        st.schedule([&](auto& session) { received.set(session.getAuthEnvironment()); });
    });

    asio::io_context io;
    asio::local::stream_protocol::socket client(io);
    client.connect(makeProxyUnixSockPath(opts.port, opts.unixProxySocketPrefix));
    asio::write(client, asio::buffer(header));
    return received.get();
}

/**
 * Sends the given PROXY header on the proxy unix domain socket. The server rejects it, and closes
 * the connection.
 */
void expectProxyHeaderRejected(const std::vector<uint8_t>& header) {
    UnixDomainSocketTempDir tempDir;
    auto opts = defaultTLAOptions();
    opts.priorityPort = 1044;
    opts.unixProxySocketPrefix = tempDir.path().string();

    TestFixture tf(opts);
    asio::io_context io;
    asio::local::stream_protocol::socket client(io);
    client.connect(makeProxyUnixSockPath(opts.port, opts.unixProxySocketPrefix));
    asio::write(client, asio::buffer(header));

    // The server closes the connection when the header is rejected. The read sees end of file, or
    // a connection reset if the server closes the socket while the header is still unread.
    char byte;
    std::error_code ec;
    asio::read(client, asio::buffer(&byte, 1), ec);
    ASSERT_TRUE(ec == asio::error::eof || ec == asio::error::connection_reset) << ec.message();
}

/** An expected address of the restriction environment. A port of 0 means it is not checked. */
struct ExpectedEndpoint {
    std::string addr;
    int port;
};

// The sentinel address of a unix domain socket, which is not an IP address.
const ExpectedEndpoint kUnixSocket{"(UNIX)", 0};
// The peer and listener in the socket addresses TLV of makeProxyHeaderWithSocketAddrs.
const ExpectedEndpoint kSocketAddrsPeer{proxy_protocol_test_util::kSocketAddrsPeerV4,
                                        proxy_protocol_test_util::kSocketAddrsPeerPort};
const ExpectedEndpoint kSocketAddrsListener{proxy_protocol_test_util::kSocketAddrsListenerV4,
                                            proxy_protocol_test_util::kSocketAddrsListenerPort};
// The source in the address block of makeProxyHeaderWithSocketAddrs.
const ExpectedEndpoint kAddrBlockSource{kAddrBlockSrcV4, kAddrBlockSrcPort};

/**
 * The client source and the server address that the restriction environment is expected to
 * have.
 */
struct ExpectedAuthEnvironment {
    ExpectedEndpoint source;
    ExpectedEndpoint server;
};

struct SocketAddrsTlvModeParam {
    // The proxyUnixSocketSocketAddrsTlvMode server parameter.
    SocketAddrsTlvMode tlvMode;
    // The clientSourceAuthenticationRestrictionMode server parameter, "peer" or "origin".
    std::string clientSourceMode;
    SocketAddrsTlvPresence socketAddrsTlv;
    ExpectedAuthEnvironment expected;
};

MATCHER_P(EqualsEndpoint, expected, "") {
    if (expected.addr == kUnixSocket.addr) {
        return !arg.isIP();
    }
    return arg.getAddr() == expected.addr && static_cast<int>(arg.getPort()) == expected.port;
}

class ProxyUnixSocketAuthEnvironmentNonLocalAcceptTest
    : public ::testing::TestWithParam<SocketAddrsTlvModeParam> {};

/**
 * Each combination of the mode, the restriction mode, and whether the header contains the TLV gives
 * the expected restriction environment of a session on the proxy unix domain socket. Without the
 * TLV in "prefer" and "ignore" mode, the environment keeps the unix domain socket addresses, which
 * are not IP addresses. In origin mode the client source is still the header source.
 */
TEST_P(ProxyUnixSocketAuthEnvironmentNonLocalAcceptTest, BuildsAuthEnvironment) {
    const auto& [tlvMode, clientSourceMode, socketAddrsTlv, expected] = GetParam();
    unittest::ServerParameterGuard tlvModeGuard{"proxyUnixSocketSocketAddrsTlvMode",
                                                std::string(toString(tlvMode))};
    unittest::ServerParameterGuard clientSourceModeGuard{
        "clientSourceAuthenticationRestrictionMode", clientSourceMode};

    const auto env =
        sendProxyHeaderAndGetAuthEnvironment(makeProxyHeaderWithSocketAddrs(socketAddrsTlv));
    EXPECT_THAT(env.getClientSource(), EqualsEndpoint(expected.source));
    EXPECT_THAT(env.getServerAddress(), EqualsEndpoint(expected.server));
}

INSTANTIATE_TEST_SUITE_P(
    AuthEnvironmentSources,
    ProxyUnixSocketAuthEnvironmentNonLocalAcceptTest,
    ::testing::Values(
        // "ignore" never uses the TLV, so the environment keeps the unix domain socket addresses.
        SocketAddrsTlvModeParam{.tlvMode = kIgnore,
                                .clientSourceMode = "peer",
                                .socketAddrsTlv = kPresent,
                                .expected = {.source = kUnixSocket, .server = kUnixSocket}},
        SocketAddrsTlvModeParam{.tlvMode = kIgnore,
                                .clientSourceMode = "peer",
                                .socketAddrsTlv = kAbsent,
                                .expected = {.source = kUnixSocket, .server = kUnixSocket}},
        SocketAddrsTlvModeParam{.tlvMode = kIgnore,
                                .clientSourceMode = "origin",
                                .socketAddrsTlv = kPresent,
                                .expected = {.source = kAddrBlockSource, .server = kUnixSocket}},
        SocketAddrsTlvModeParam{.tlvMode = kIgnore,
                                .clientSourceMode = "origin",
                                .socketAddrsTlv = kAbsent,
                                .expected = {.source = kAddrBlockSource, .server = kUnixSocket}},
        // "prefer" uses the TLV if the header has it, otherwise the unix domain socket addresses.
        SocketAddrsTlvModeParam{
            .tlvMode = kPrefer,
            .clientSourceMode = "peer",
            .socketAddrsTlv = kPresent,
            .expected = {.source = kSocketAddrsPeer, .server = kSocketAddrsListener}},
        SocketAddrsTlvModeParam{.tlvMode = kPrefer,
                                .clientSourceMode = "peer",
                                .socketAddrsTlv = kAbsent,
                                .expected = {.source = kUnixSocket, .server = kUnixSocket}},
        SocketAddrsTlvModeParam{
            .tlvMode = kPrefer,
            .clientSourceMode = "origin",
            .socketAddrsTlv = kPresent,
            .expected = {.source = kAddrBlockSource, .server = kSocketAddrsListener}},
        SocketAddrsTlvModeParam{.tlvMode = kPrefer,
                                .clientSourceMode = "origin",
                                .socketAddrsTlv = kAbsent,
                                .expected = {.source = kAddrBlockSource, .server = kUnixSocket}},
        // "require" uses the TLV. A header without it is rejected, which is tested separately.
        SocketAddrsTlvModeParam{
            .tlvMode = kRequire,
            .clientSourceMode = "peer",
            .socketAddrsTlv = kPresent,
            .expected = {.source = kSocketAddrsPeer, .server = kSocketAddrsListener}},
        SocketAddrsTlvModeParam{
            .tlvMode = kRequire,
            .clientSourceMode = "origin",
            .socketAddrsTlv = kPresent,
            .expected = {.source = kAddrBlockSource, .server = kSocketAddrsListener}}),
    [](const ::testing::TestParamInfo<SocketAddrsTlvModeParam>& info) {
        return capitalized(toString(info.param.tlvMode)) +
            capitalized(info.param.clientSourceMode) +
            (info.param.socketAddrsTlv == kPresent ? "WithTlv" : "WithoutTlv");
    });

class ProxyUnixSocketAuthEnvironmentNonLocalRejectTest
    : public ::testing::TestWithParam<std::string> {};

/**
 * In "require" mode, a client connection on the proxy unix domain socket whose header has no
 * socket addresses TLV is rejected, in either restriction mode.
 */
TEST_P(ProxyUnixSocketAuthEnvironmentNonLocalRejectTest,
       RejectsHeaderWithoutSocketAddrsTlvInRequireMode) {
    unittest::ServerParameterGuard tlvMode{"proxyUnixSocketSocketAddrsTlvMode",
                                           std::string(toString(kRequire))};
    unittest::ServerParameterGuard clientSourceMode{"clientSourceAuthenticationRestrictionMode",
                                                    GetParam()};
    expectProxyHeaderRejected(makeProxyHeaderWithSocketAddrs(kAbsent));
}

INSTANTIATE_TEST_SUITE_P(AuthRestrictionModes,
                         ProxyUnixSocketAuthEnvironmentNonLocalRejectTest,
                         ::testing::Values("peer", "origin"),
                         [](const ::testing::TestParamInfo<std::string>& info) {
                             return capitalized(info.param);
                         });

/** A LOCAL header's socket addresses TLV, if any. */
struct LocalHeaderParam {
    SocketAddrsTlvMode tlvMode;
    boost::optional<std::vector<uint8_t>> tlvValue;
};

class ProxyUnixSocketAuthEnvironmentLocalHeaderAcceptTest
    : public ::testing::TestWithParam<LocalHeaderParam> {};

/**
 * A LOCAL header has no client. Without the TLV, the server accepts it in every mode, and its
 * environment stays at the unix domain socket addresses. With the TLV, "ignore" mode accepts it
 * without reading the TLV, and "prefer" and "require" mode reject it.
 */
TEST_P(ProxyUnixSocketAuthEnvironmentLocalHeaderAcceptTest, AcceptsLocalHeader) {
    const auto& [tlvMode, tlvValue] = GetParam();
    unittest::ServerParameterGuard tlvModeGuard{"proxyUnixSocketSocketAddrsTlvMode",
                                                std::string(toString(tlvMode))};
    unittest::ServerParameterGuard clientSourceModeGuard{
        "clientSourceAuthenticationRestrictionMode", "peer"};

    const auto env = sendProxyHeaderAndGetAuthEnvironment(makeProxyLocalHeader(tlvValue));
    EXPECT_THAT(env.getClientSource(), EqualsEndpoint(kUnixSocket));
    EXPECT_THAT(env.getServerAddress(), EqualsEndpoint(kUnixSocket));
}

INSTANTIATE_TEST_SUITE_P(
    TlvModeAndPresence,
    ProxyUnixSocketAuthEnvironmentLocalHeaderAcceptTest,
    ::testing::Values(LocalHeaderParam{.tlvMode = kIgnore, .tlvValue = boost::none},
                      LocalHeaderParam{.tlvMode = kIgnore,
                                       .tlvValue = makeTestIpv4SocketAddrsValue()},
                      LocalHeaderParam{.tlvMode = kPrefer, .tlvValue = boost::none},
                      LocalHeaderParam{.tlvMode = kRequire, .tlvValue = boost::none}),
    [](const ::testing::TestParamInfo<LocalHeaderParam>& info) {
        return capitalized(toString(info.param.tlvMode)) +
            (info.param.tlvValue ? "WithTlv" : "WithoutTlv");
    });

class ProxyUnixSocketAuthEnvironmentLocalHeaderRejectTest
    : public ::testing::TestWithParam<SocketAddrsTlvMode> {};

/**
 * The server rejects a LOCAL header that has the socket addresses TLV in "prefer" and "require"
 * mode, and closes the connection.
 */
TEST_P(ProxyUnixSocketAuthEnvironmentLocalHeaderRejectTest, RejectsLocalHeaderWithSocketAddrsTlv) {
    const auto tlvMode = GetParam();
    unittest::ServerParameterGuard tlvModeGuard{"proxyUnixSocketSocketAddrsTlvMode",
                                                std::string(toString(tlvMode))};
    unittest::ServerParameterGuard clientSourceModeGuard{
        "clientSourceAuthenticationRestrictionMode", "peer"};
    expectProxyHeaderRejected(makeProxyLocalHeader(makeTestIpv4SocketAddrsValue()));
}

INSTANTIATE_TEST_SUITE_P(TlvModes,
                         ProxyUnixSocketAuthEnvironmentLocalHeaderRejectTest,
                         ::testing::Values(kPrefer, kRequire),
                         [](const ::testing::TestParamInfo<SocketAddrsTlvMode>& info) {
                             return capitalized(toString(info.param));
                         });

struct Ipv6AuthEnvironmentParam {
    std::string clientSourceMode;
    ExpectedEndpoint expectedSource;
};

class ProxyUnixSocketAuthEnvironmentNonLocalIpv6AcceptTest
    : public ::testing::TestWithParam<Ipv6AuthEnvironmentParam> {};

/**
 * An IPv6 socket addresses TLV builds the environment in "peer" and "origin" mode. In "peer" mode,
 * the client source is the TLV peer. In "origin" mode, it is the source in the address block. The
 * server is the TLV listener in both modes.
 */
TEST_P(ProxyUnixSocketAuthEnvironmentNonLocalIpv6AcceptTest, BuildsAuthEnvironment) {
    const auto& [clientSourceMode, expectedSource] = GetParam();
    unittest::ServerParameterGuard mode{"clientSourceAuthenticationRestrictionMode",
                                        clientSourceMode};
    const auto env = sendProxyHeaderAndGetAuthEnvironment(makeProxyHeaderWithIpv6SocketAddrs());
    EXPECT_THAT(env.getClientSource(), EqualsEndpoint(expectedSource));
    EXPECT_THAT(
        env.getServerAddress(),
        EqualsEndpoint(ExpectedEndpoint{proxy_protocol_test_util::kSocketAddrsListenerV6,
                                        proxy_protocol_test_util::kSocketAddrsListenerPort}));
}

INSTANTIATE_TEST_SUITE_P(
    AuthRestrictionModes,
    ProxyUnixSocketAuthEnvironmentNonLocalIpv6AcceptTest,
    ::testing::Values(
        Ipv6AuthEnvironmentParam{
            .clientSourceMode = "peer",
            .expectedSource = ExpectedEndpoint{proxy_protocol_test_util::kSocketAddrsPeerV6,
                                               proxy_protocol_test_util::kSocketAddrsPeerPort}},
        Ipv6AuthEnvironmentParam{
            .clientSourceMode = "origin",
            .expectedSource = ExpectedEndpoint{kAddrBlockSrcV6, kAddrBlockSrcPort}}),
    [](const ::testing::TestParamInfo<Ipv6AuthEnvironmentParam>& info) {
        return capitalized(info.param.clientSourceMode);
    });

/**
 * A TCP connection is not a proxy unix domain socket connection, so "require" does not affect it.
 * The session starts with the TCP socket addresses, as it does without the TLV setting.
 */
TEST(AsioTransportLayer, RequireModeDoesNotAffectTcpConnections) {
    unittest::ServerParameterGuard tlvMode{"proxyUnixSocketSocketAddrsTlvMode",
                                           std::string(toString(kRequire))};
    TestFixture tf;
    Notification<RestrictionEnvironment> received;
    tf.sessionManager().setOnStartSession([&](test::SessionThread& st) {
        st.schedule([&](auto& session) { received.set(session.getAuthEnvironment()); });
    });

    SyncClient conn(tf.tla().listenerMainPort());
    const auto env = received.get();
    ASSERT_TRUE(env.getClientSource().isIP());
    ASSERT_TRUE(env.getServerAddress().isIP());
}

#endif  // _WIN32

#ifdef __linux__
/**
 * Test that the server successfully captures the TCP socket queue depth, and places the value both
 * into the AsioTransportLayer class and FTDC output.
 */
TEST(AsioTransportLayer, TCPCheckQueueDepth) {
    // Set the listenBacklog to a parameter greater than the number of connection threads we intend
    // to create (temporarily).
    ScopeGuard sg = [v = std::exchange(serverGlobalParams.listenBacklog, 10)] {
        serverGlobalParams.listenBacklog = v;
    };
    TestFixture tf;

    LOGV2(6400501, "Starting and hanging three connection threads");
    tf.setUpHangDuringAcceptingFirstConnection();

    ON_BLOCK_EXIT([&] {
        LOGV2(6400503, "Stopping failpoints, shutting down test");
        tf.stopHangDuringAcceptingConnection();
    });

    ConnectionThread connectThread1(tf.tla().listenerMainPort());
    ConnectionThread connectThread2(tf.tla().listenerMainPort());
    ConnectionThread connectThread3(tf.tla().listenerMainPort());

    tf.waitForHangDuringAcceptingFirstConnection();
    connectThread1.wait();
    connectThread2.wait();
    connectThread3.wait();

    LOGV2(6400502, "Processing one connection thread");

    tf.waitForHangDuringAcceptingNextConnection();

    const auto& depths = tf.tla().getListenerSocketBacklogQueueDepths();
    ASSERT_EQ(depths.size(), 1);

    auto depth = depths[0];
    ASSERT_EQ(depth.first.getPort(), tf.tla().listenerMainPort());
    ASSERT_EQ(depth.second, 2);


    BSONObjBuilder tlaFTDCBuilder;
    tf.tla().appendStatsForServerStatus(&tlaFTDCBuilder);
    BSONObj tlaFTDCStats = tlaFTDCBuilder.obj();

    const auto& queueDepthsArray =
        tlaFTDCStats.getField("listenerSocketBacklogQueueDepths").Array();
    ASSERT_EQ(queueDepthsArray.size(), 1);

    const auto& queueDepthObj = queueDepthsArray[0].Obj();
    ASSERT_EQ(HostAndPort(queueDepthObj.firstElementFieldName()).port(),
              tf.tla().listenerMainPort());
    ASSERT_EQ(queueDepthObj.firstElement().Int(), 2);
}
#endif

TEST(AsioTransportLayer, ThrowOnNetworkErrorInEnsureSync) {
    TestFixture tf;
    Notification<test::SessionThread*> mockSessionCreated;
    tf.sessionManager().setOnStartSession(
        [&](test::SessionThread& st) { mockSessionCreated.set(&st); });

    ConnectionThread connectThread(tf.tla().listenerMainPort(), &setNoLinger);

    // We set the timeout to ensure that the setsockopt calls are actually made in ensureSync()
    auto& st = *mockSessionCreated.get();
    st.session()->setTimeout(Milliseconds{500});

    // Synchronize with the connection thread to ensure the connection is closed only after the
    // connection thread returns from calling `setsockopt`.
    connectThread.wait();
    connectThread.close();

    // On Mac, setsockopt will immediately throw a SocketException since the socket is closed.
    // On Linux, reading the closed socket yields EOF, which maps to ConnectionClosedByPeer.
    // We allow for any of these here.
    using namespace unittest::match;
    ASSERT_THAT(st.session()->sourceMessage().getStatus(),
                StatusIs(AnyOf(Eq(ErrorCodes::HostUnreachable),
                               Eq(ErrorCodes::SocketException),
                               Eq(ErrorCodes::ConnectionClosedByPeer)),
                         Any()));
}

TEST(AsioTransportLayer, ListenerProcessingTimeHistogram) {
    TestFixture tf;
    auto& duringFp = asioTransportLayerHangDuringAcceptCallback;
    auto& beforeFp = asioTransportLayerHangBeforeAcceptCallback;
    const auto duringEntered = duringFp.setMode(FailPoint::alwaysOn);
    ON_BLOCK_EXIT([&] {
        duringFp.setMode(FailPoint::off);
        beforeFp.setMode(FailPoint::off);
    });

    ConnectionThread connectThread(tf.tla().listenerMainPort());
    duringFp.waitForTimesEntered(duringEntered + 1);
    connectThread.wait();

    // Resuming the callback with hangBefore enabled parks it right after its ScopeGuard (which
    // records the processing time) but before the acceptor is re-armed, guaranteeing exactly one
    // histogram entry.
    const auto beforeEntered = beforeFp.setMode(FailPoint::alwaysOn);
    duringFp.setMode(FailPoint::off);
    beforeFp.waitForTimesEntered(beforeEntered + 1);

    BSONObjBuilder bob;
    tf.tla().appendStatsForServerStatus(&bob);
    const auto output = bob.obj();
    const auto histogramOutput = output["listenerProcessingTimeHistogram"].Obj();

    long long bucketCounts = 0;
    for (const auto& bucket : histogramOutput) {
        if (bucket.fieldNameStringData() != "totalCount")
            bucketCounts += bucket.Obj()["count"].Long();
    }
    ASSERT_EQ(bucketCounts, 1);
    ASSERT_EQ(histogramOutput["totalCount"].Long(), 1);
}

/**
 * Picks an available TCP port on `testHostAddr()`. On Linux and Windows, holds the port with a
 * bound socket that isn't listening, so that `bind(0)` elsewhere won't pick it, while a server that
 * sets `SO_REUSEADDR` can still bind it.
 * On other platforms (macOS and BSDs), another process might take the port before the server binds
 * it.
 */
class ReservedPort {
public:
    ReservedPort() : _acceptor(_ioContext) {
        const asio::ip::tcp::endpoint endpoint(testHostAddr(), 0);
        _acceptor.open(endpoint.protocol());
        _acceptor.set_option(asio::ip::tcp::acceptor::reuse_address(true));
        _acceptor.bind(endpoint);
        _port = _acceptor.local_endpoint().port();
#if !defined(__linux__) && !defined(_WIN32)
        // Other platforms won't let the server bind a port that this socket holds.
        _acceptor.close();
#endif
    }

    int port() const {
        return _port;
    }

private:
    asio::io_context _ioContext;
    asio::ip::tcp::acceptor _acceptor;
    int _port;
};

TEST(AsioTransportLayer, SECLStopDuringPriorityListenerStartup) {
    unittest::ServerParameterGuard featureFlag{"featureFlagSessionEstablishmentConcurrencyLimiter",
                                               true};
    ScopedValueGuard<bool> secl{gSessionEstablishmentConcurrencyLimiterEnabled, true};
    ReservedPort priority;
    auto options = defaultTLAOptions();
    options.priorityPort = priority.port();
    stopDuringListenerStartup(options);
}

constexpr std::string_view kProxyV1Header = "PROXY TCP4 192.168.0.1 192.168.0.11 56324 443\r\n";

/** Returns a serialized OP_MSG containing a `ping` command. */
std::string pingBytes() {
    OpMsgBuilder builder;
    builder.setBody(BSON("ping" << 1));
    Message msg = builder.finish();
    msg.header().setResponseToMsgId(0);
    msg.header().setId(0);
    OpMsg::appendChecksum(&msg);
    return std::string(msg.buf(), msg.size());
}


/**
 * A version 2 PROXY header for TCP over IPv4, from 127.0.0.1:12345 to 127.0.0.2:443, with one NOOP
 * TLV of `tlvSize` bytes.
 */
std::string makeProxyV2Header(uint16_t tlvSize) {
    using namespace std::literals::string_view_literals;
    const uint16_t length = 12 + 3 + tlvSize;
    std::string header(kProxyV2Signature);
    header += "\x21\x11"sv;  // version 2 PROXY command; AF_INET, STREAM
    // big-endian size of rest of the header, after these two bytes
    header += static_cast<char>(length >> 8);
    header += static_cast<char>(length & 0xFF);
    header +=
        "\x7F\x00\x00\x01"  // source address (127.0.0.1)
        "\x7F\x00\x00\x02"  // destination address (127.0.0.2)
        "\x30\x39"          // source port (12345)
        "\x01\xBB"sv;       // destination port (443)
    header += '\x04';       // TLV PP2_TYPE_NOOP
    // big-endian size of the value (the V in TLV).
    header += static_cast<char>(tlvSize >> 8);
    header += static_cast<char>(tlvSize & 0xFF);
    // the value
    header.append(tlvSize, '\0');
    return header;
}

/**
 * A transport layer with event-driven PROXY protocol header parsing enabled (the SECL feature flag
 * and server parameter), listening on a load balancer port and on a proxy unix socket. Records the
 * source endpoint and the first message of the first session.
 *
 * The actual `TransportLayer` implementation is `*_fixture._tla`.
 */
class EventDrivenProxyServer {
public:
    EventDrivenProxyServer() : _fixture(_options()) {
        _fixture.sessionManager().setOnStartSession([this](test::SessionThread& st) {
            sourceEndpoint.set(st.session()->getSourceRemoteEndpoint());
            st.schedule([this](auto& session) { received.set(session.sourceMessage()); });
        });
    }

    asio::ip::tcp::socket connectToLoadBalancerPort(asio::io_context& ioContext) {
        asio::ip::tcp::socket socket(ioContext);
        socket.connect(asio::ip::tcp::endpoint(testHostAddr(), _reservedPort.port()));
        return socket;
    }

#ifndef _WIN32
    asio::local::stream_protocol::socket connectToProxyUnixSocket(asio::io_context& ioContext) {
        asio::local::stream_protocol::socket socket(ioContext);
        socket.connect(asio::local::stream_protocol::endpoint(
            makeProxyUnixSockPath(defaultTLAOptions().port, _proxySocketDir.path().string())));
        return socket;
    }
#endif

    Notification<HostAndPort> sourceEndpoint;
    Notification<StatusWith<Message>> received;

private:
    AsioTransportLayer::Options _options() {
        auto options = defaultTLAOptions();
        options.loadBalancerPort = _reservedPort.port();
#ifndef _WIN32
        options.unixProxySocketPrefix = _proxySocketDir.path().string();
#endif
        return options;
    }

    unittest::ServerParameterGuard _featureFlag{"featureFlagSessionEstablishmentConcurrencyLimiter",
                                                true};
    ScopedValueGuard<bool> _secl{gSessionEstablishmentConcurrencyLimiterEnabled, true};
    ReservedPort _reservedPort;
#ifndef _WIN32
    UnixDomainSocketTempDir _proxySocketDir;
#endif
    TestFixture _fixture;
};

// Verifies that, with event-driven PROXY parsing, a connection to the load balancer port has its
// PROXY header read and applied, and then becomes a session that reads the message that followed
// the header.
TEST(AsioTransportLayer, EventDrivenProxyProtocol) {
    EventDrivenProxyServer server;
    asio::io_context ioContext;
    auto socket = server.connectToLoadBalancerPort(ioContext);
    asio::write(socket, asio::buffer(std::string(kProxyV1Header) + pingBytes()));

    ASSERT_EQ(server.sourceEndpoint.get(), HostAndPort("192.168.0.1", 56324));
    ASSERT_OK(server.received.get().getStatus());
}

// Verifies that, with event-driven PROXY parsing, the server closes a connection to the load
// balancer port whose PROXY header is invalid, without starting a session.
TEST(AsioTransportLayer, EventDrivenProxyProtocolInvalidHeader) {
    EventDrivenProxyServer server;
    asio::io_context ioContext;
    auto socket = server.connectToLoadBalancerPort(ioContext);
    asio::write(socket, asio::buffer(std::string_view("GARBAGE\r\n")));

    char byte;
    std::error_code ec;
    (void)socket.read_some(asio::buffer(&byte, 1), ec);
    ASSERT(ec) << "expected the server to close the connection";
    ASSERT_FALSE(server.sourceEndpoint);
}

#ifndef _WIN32
// Verifies that, with event-driven PROXY parsing, the proxy unix socket accepts a PROXY header
// larger than the load balancer port's limit, and then starts a session that reads the message that
// followed the header.
TEST(AsioTransportLayer, EventDrivenProxyProtocolLargeHeader) {
    EventDrivenProxyServer server;
    asio::io_context ioContext;
    auto socket = server.connectToProxyUnixSocket(ioContext);

    // Larger than the limit on the load balancer port. Only the proxy unix socket accepts headers
    // this large.
    const auto header = makeProxyV2Header(1000);
    ASSERT_GT(header.size(), kDefaultProxyProtocolHeaderReadSize);
    asio::write(socket, asio::buffer(header + pingBytes()));

    ASSERT_EQ(server.sourceEndpoint.get(), HostAndPort("127.0.0.1", 12345));
    ASSERT_OK(server.received.get().getStatus());
}
#endif

/**
 * A transport layer with the Session Establishment Concurrency Limiter (SECL) enabled. Listens on a
 * load balancer port, on proxy unix sockets, and, if `withPriorityPort`, on a priority port.
 */
class SECLServer {
public:
    explicit SECLServer(int establishmentThreads = 2, bool withPriorityPort = false)
        : _threads{gIngressEstablishmentThreads, establishmentThreads},
          _priorityThreads{gIngressEstablishmentPriorityThreads, establishmentThreads},
          _fixture{_options(withPriorityPort)} {}

    TestFixture& fixture() {
        return _fixture;
    }

    int port() {
        return _fixture.tla().listenerMainPort();
    }

    int priorityPort() {
        return _reservedPriorityPort->port();
    }

    asio::ip::tcp::socket connectToMainPort(asio::io_context& ioContext) {
        asio::ip::tcp::socket socket(ioContext);
        socket.connect(asio::ip::tcp::endpoint(testHostAddr(), port()));
        return socket;
    }

    asio::ip::tcp::socket connectToLoadBalancerPort(asio::io_context& ioContext) {
        asio::ip::tcp::socket socket(ioContext);
        socket.connect(asio::ip::tcp::endpoint(testHostAddr(), _reservedLoadBalancerPort.port()));
        return socket;
    }

#ifndef _WIN32
    asio::local::stream_protocol::socket connectToProxyUnixSocket(asio::io_context& ioContext,
                                                                  int port) {
        asio::local::stream_protocol::socket socket(ioContext);
        socket.connect(asio::local::stream_protocol::endpoint(
            makeProxyUnixSockPath(port, _proxySocketDir.path().string())));
        return socket;
    }
#endif

    BSONObj stats() {
        BSONObjBuilder bob;
        _fixture.tla().appendStatsForServerStatus(&bob);
        return bob.obj();
    }

    long long stat(std::string_view name) {
        return stats()[name].Long();
    }

    void waitForStat(std::string_view name, long long expected) {
        const auto deadline = Date_t::now() + Seconds(30);
        while (stat(name) != expected) {
            ASSERT_LT(Date_t::now(), deadline) << name << " never reached " << expected;
            sleepFor(Milliseconds(10));
        }
    }

    void waitForPendingEstablishment(long long expected) {
        waitForStat("connsPendingEstablishment", expected);
    }

private:
    AsioTransportLayer::Options _options(bool withPriorityPort) {
        auto options = defaultTLAOptions();
        if (withPriorityPort) {
            _reservedPriorityPort.emplace();
            options.priorityPort = _reservedPriorityPort->port();
        }
        options.loadBalancerPort = _reservedLoadBalancerPort.port();
#ifndef _WIN32
        options.unixProxySocketPrefix = _proxySocketDir.path().string();
#endif
        return options;
    }

    unittest::ServerParameterGuard _featureFlag{"featureFlagSessionEstablishmentConcurrencyLimiter",
                                                true};
    ScopedValueGuard<bool> _secl{gSessionEstablishmentConcurrencyLimiterEnabled, true};
    ScopedValueGuard<int> _threads;
    ScopedValueGuard<int> _priorityThreads;
    boost::optional<ReservedPort> _reservedPriorityPort;
    ReservedPort _reservedLoadBalancerPort;
#ifndef _WIN32
    UnixDomainSocketTempDir _proxySocketDir;
#endif
    TestFixture _fixture;
};

/** A value for ingressConnectionEstablishmentRateLimiterBypass that matches the test's clients. */
BSONObj clientBypassList() {
    return BSON("ranges" << BSON_ARRAY(testHostName() + "/32"));
}

/**
 * Returns the error that ends reading, which happens when the server closes the socket, or no error
 * if the server leaves the socket open until the timeout.
 */
std::error_code readUntilClosed(asio::ip::tcp::socket& socket,
                                std::chrono::seconds timeout = std::chrono::seconds(30)) {
    auto& ioContext = static_cast<asio::io_context&>(socket.get_executor().context());
    char byte;
    std::error_code result;
    bool timedOut = false;
    std::function<void()> readNext = [&] {
        socket.async_read_some(asio::buffer(&byte, 1), [&](const std::error_code& ec, size_t) {
            if (ec) {
                result = ec;
            } else if (!timedOut) {
                readNext();
            }
        });
    };
    readNext();
    ioContext.restart();
    ioContext.run_for(timeout);
    if (!result) {
        timedOut = true;
        socket.cancel();
        ioContext.restart();
        ioContext.run();
        return {};
    }
    return result;
}

TEST(AsioTransportLayer, SECLReadTimeoutDoesNotRearm) {
    TCPSocketPair sockets;
    auto& client = sockets.clientSocket();
    asio::write(sockets.serverSocket(), asio::buffer("ab", 2));
    sockets.serverSocket().shutdown(asio::ip::tcp::socket::shutdown_send);
    client.wait(asio::ip::tcp::socket::wait_read);
    ASSERT_FALSE(readUntilClosed(client, std::chrono::seconds(0)));
    char byte;
    ASSERT_EQ(client.read_some(asio::buffer(&byte, 1)), 1);
}

TEST(AsioTransportLayer, SECLPlaintextSessionReadsFirstMessage) {
    SECLServer server;
    Notification<StatusWith<Message>> received;
    server.fixture().sessionManager().setOnStartSession([&](test::SessionThread& st) {
        st.schedule([&](auto& session) { received.set(session.sourceMessage()); });
    });

    SyncClient client(server.port());
    ping(client);
    ASSERT_OK(received.get().getStatus());
    server.waitForPendingEstablishment(0);
}

TEST(AsioTransportLayer, SECLRejectsConnectionsOverPendingLimit) {
    unittest::ServerParameterGuard limit{"ingressEstablishmentMaxPendingConnections", 1LL};
    SECLServer server;
    Notification<StatusWith<Message>> received;
    server.fixture().sessionManager().setOnStartSession([&](test::SessionThread& st) {
        st.schedule([&](auto& session) { received.set(session.sourceMessage()); });
    });

    asio::io_context ioContext;
    auto pending = server.connectToMainPort(ioContext);
    server.waitForPendingEstablishment(1);

    auto rejected = server.connectToMainPort(ioContext);
    ASSERT(readUntilClosed(rejected));
    ASSERT_EQ(server.stat("connsRejectedDueToMaxPendingEstablishment"), 1);

    asio::write(pending, asio::buffer(pingBytes()));
    ASSERT_OK(received.get().getStatus());
}

TEST(AsioTransportLayer, SECLTimesOutSilentClient) {
    unittest::ServerParameterGuard timeout{"ingressEstablishmentTimeoutMillis", 200};
    SECLServer server;
    AtomicWord<bool> sessionStarted{false};
    server.fixture().sessionManager().setOnStartSession(
        [&](test::SessionThread&) { sessionStarted.store(true); });

    asio::io_context ioContext;
    auto socket = server.connectToMainPort(ioContext);
    // Less than a message header, so the server cannot classify the connection.
    asio::write(socket, asio::buffer(pingBytes().substr(0, 4)));
    ASSERT(readUntilClosed(socket));
    ASSERT_FALSE(sessionStarted.load());
    server.waitForPendingEstablishment(0);
}

TEST(AsioTransportLayer, SECLDeadlineIncludesTimeWaitingForAWorker) {
    Notification<void> workerBlocked;
    Notification<void> resumeWorker;
    SECLServer server(1);
    auto& manager = server.fixture().sessionManager();
    manager.setOnStartSession([&](test::SessionThread&) {
        if (!workerBlocked) {
            workerBlocked.set();
            resumeWorker.get();
        }
    });

    asio::io_context ioContext;
    auto first = server.connectToMainPort(ioContext);
    asio::ip::tcp::socket queued(ioContext);
    {
        ON_BLOCK_EXIT([&] { resumeWorker.set(); });
        asio::write(first, asio::buffer(pingBytes()));
        workerBlocked.get();

        unittest::ServerParameterGuard timeout{"ingressEstablishmentTimeoutMillis", 100};
        queued = server.connectToMainPort(ioContext);
        asio::write(queued, asio::buffer(pingBytes()));
        server.waitForPendingEstablishment(1);
        sleepFor(Milliseconds{150});
    }
    // Neither the buffered header nor restoring the timeout should revive this admission.
    server.waitForPendingEstablishment(0);
    server.fixture().tla().stopAcceptingSessions();
    ASSERT_EQ(manager.numStartedAdmittedSessions(), 1);
    ASSERT_EQ(server.stat("connsEstablishmentFailed"), 1);
    ASSERT(readUntilClosed(queued));
}

TEST(AsioTransportLayer, SECLDeadlineBoundsProxyHeaderRead) {
    unittest::ServerParameterGuard timeout{"ingressEstablishmentTimeoutMillis", 200};
    SECLServer server;
    asio::io_context ioContext;
    auto socket = server.connectToLoadBalancerPort(ioContext);
    ASSERT(readUntilClosed(socket, std::chrono::seconds(5)));
    server.waitForStat("connsEstablishmentFailed", 1);
}

TEST(AsioTransportLayer, SECLIgnoresZeroProxyProtocolTimeout) {
    unittest::ServerParameterGuard proxyTimeout{"proxyProtocolTimeoutSecs", 0};
    SECLServer server;
    asio::io_context ioContext;
    auto socket = server.connectToLoadBalancerPort(ioContext);
    asio::write(socket, asio::buffer(std::string(kProxyV1Header) + pingBytes()));
    server.waitForStat("connsEstablishmentSucceeded", 1);
}

TEST(AsioTransportLayer, SECLShutdownEndsPendingEstablishment) {
    asio::io_context ioContext;
    asio::ip::tcp::socket socket(ioContext);
    auto server = std::make_unique<SECLServer>();
    socket.connect(asio::ip::tcp::endpoint(testHostAddr(), server->port()));
    server->waitForPendingEstablishment(1);

    // Well under both the establishment timeout and the listener's drain timeout.
    Timer timer;
    server.reset();
    ASSERT_LT(timer.millis(), 5000);
    ASSERT(readUntilClosed(socket));
}

TEST(AsioTransportLayer, SECLManyConcurrentConnections) {
    constexpr int kClients = 32;
    WaitableAtomic<int> messages{0};
    SECLServer server(4);
    server.fixture().sessionManager().setOnStartSession([&](test::SessionThread& st) {
        st.schedule([&](auto& session) {
            ASSERT_OK(session.sourceMessage());
            messages.fetchAndAdd(1);
            messages.notifyAll();
        });
    });

    std::vector<std::unique_ptr<SyncClient>> clients;
    for (int i = 0; i < kClients; ++i) {
        clients.push_back(std::make_unique<SyncClient>(server.port()));
    }
    for (auto& client : clients) {
        ping(*client);
    }
    for (int n = messages.load(); n < kClients; n = messages.load()) {
        messages.wait(n);
    }
    server.waitForPendingEstablishment(0);
}

TEST(AsioTransportLayer, SECLEstablishesNonExemptConnectionOnMainListener) {
    SECLServer server(2, true);
    Notification<std::string> startedOn;
    server.fixture().sessionManager().setOnStartSession(
        [&](test::SessionThread&) { startedOn.set(std::string(getThreadName())); });

    SyncClient client(server.port());
    ping(client);
    ASSERT_TRUE(startedOn.get().starts_with("listener-")) << startedOn.get();
    ASSERT_EQ(server.stat("connsEstablishmentExempted"), 0);
}

TEST(AsioTransportLayer, SECLEstablishesExemptConnectionOnPriorityListener) {
    unittest::ServerParameterGuard bypass{"ingressConnectionEstablishmentRateLimiterBypass",
                                          clientBypassList()};
    SECLServer server(2, true);
    Notification<std::pair<std::string, bool>> started;
    server.fixture().sessionManager().setOnStartSession([&](test::SessionThread& st) {
        started.set({std::string(getThreadName()), st.session()->isConnectedToPriorityPort()});
    });

    SyncClient client(server.port());
    ping(client);
    const auto [threadName, isConnectedToPriorityPort] = started.get();
    ASSERT_TRUE(threadName.starts_with("listenerForPriority-")) << threadName;
    ASSERT_FALSE(isConnectedToPriorityPort);
    ASSERT_EQ(server.stat("connsEstablishmentExempted"), 1);
    server.waitForPendingEstablishment(0);
}

TEST(AsioTransportLayer, SECLAdmitsExemptConnectionWhileMainListenerIsFull) {
    unittest::ServerParameterGuard limit{"ingressEstablishmentMaxPendingConnections", 1LL};
    SECLServer server(2, true);
    Notification<std::string> startedOn;
    server.fixture().sessionManager().setOnStartSession(
        [&](test::SessionThread&) { startedOn.set(std::string(getThreadName())); });

    asio::io_context ioContext;
    auto pending = server.connectToMainPort(ioContext);
    server.waitForPendingEstablishment(1);

    unittest::ServerParameterGuard bypass{"ingressConnectionEstablishmentRateLimiterBypass",
                                          clientBypassList()};
    SyncClient exempt(server.port());
    ping(exempt);
    ASSERT_TRUE(startedOn.get().starts_with("listenerForPriority-")) << startedOn.get();
    ASSERT_EQ(server.stat("connsRejectedDueToMaxPendingEstablishment"), 0);
    server.waitForPendingEstablishment(1);
}

TEST(AsioTransportLayer, SECLExemptConnectionsWithoutPriorityPortCountTowardPendingLimit) {
    unittest::ServerParameterGuard limit{"ingressEstablishmentMaxPendingConnections", 1LL};
    WaitableAtomic<int> started{0};
    SECLServer server;
    server.fixture().sessionManager().setOnStartSession([&](test::SessionThread&) {
        started.fetchAndAdd(1);
        started.notifyAll();
    });

    asio::io_context ioContext;
    asio::ip::tcp::socket exempt1(ioContext);
    asio::ip::tcp::socket exempt2(ioContext);
    {
        unittest::ServerParameterGuard bypass{"ingressConnectionEstablishmentRateLimiterBypass",
                                              clientBypassList()};
        exempt1.connect(asio::ip::tcp::endpoint(testHostAddr(), server.port()));
        exempt2.connect(asio::ip::tcp::endpoint(testHostAddr(), server.port()));
        server.waitForPendingEstablishment(2);
    }
    ASSERT_EQ(server.stat("connsEstablishmentExempted"), 2);

    auto rejected = server.connectToMainPort(ioContext);
    ASSERT(readUntilClosed(rejected));
    ASSERT_EQ(server.stat("connsRejectedDueToMaxPendingEstablishment"), 1);

    asio::write(exempt1, asio::buffer(pingBytes()));
    asio::write(exempt2, asio::buffer(pingBytes()));
    server.waitForPendingEstablishment(0);

    SyncClient admitted(server.port());
    ping(admitted);
    for (int n = started.load(); n < 3; n = started.load()) {
        started.wait(n);
    }
    ASSERT_EQ(server.stat("connsRejectedDueToMaxPendingEstablishment"), 1);
}

TEST(AsioTransportLayer, SECLDoesNotExemptLoadBalancerConnections) {
    unittest::ServerParameterGuard bypass{"ingressConnectionEstablishmentRateLimiterBypass",
                                          clientBypassList()};
    SECLServer server(2);

    asio::io_context ioContext;
    auto socket = server.connectToLoadBalancerPort(ioContext);
    server.waitForPendingEstablishment(1);
    ASSERT_EQ(server.stat("connsEstablishmentExempted"), 0);
}

TEST(AsioTransportLayer, SECLShutdownEndsPendingExemptEstablishment) {
    unittest::ServerParameterGuard bypass{"ingressConnectionEstablishmentRateLimiterBypass",
                                          clientBypassList()};
    asio::io_context ioContext;
    asio::ip::tcp::socket socket(ioContext);
    auto server = std::make_unique<SECLServer>(2, true);
    socket.connect(asio::ip::tcp::endpoint(testHostAddr(), server->port()));
    server->waitForPendingEstablishment(1);
    ASSERT_EQ(server->stat("connsEstablishmentExempted"), 1);

    Timer timer;
    server.reset();
    ASSERT_LT(timer.millis(), 5000);
    ASSERT(readUntilClosed(socket));
}

TEST(AsioTransportLayer, SECLStopAccountsForPendingEstablishmentsOnBothListeners) {
    unittest::ServerParameterGuard bypass{"ingressConnectionEstablishmentRateLimiterBypass",
                                          clientBypassList()};
    asio::io_context ioContext;
    SECLServer server(1, true);
    // The direct connection is redirected to the priority listener. The load balancer
    // connection stays on the main listener waiting for its PROXY header.
    auto direct = server.connectToMainPort(ioContext);
    auto proxied = server.connectToLoadBalancerPort(ioContext);
    server.waitForPendingEstablishment(2);
    ASSERT_EQ(server.stat("connsEstablishmentExempted"), 1);

    server.fixture().tla().stopAcceptingSessions();

    const auto stats = server.stats();
    ASSERT_EQ(stats["connsPendingEstablishment"].Long(), 0);
    ASSERT_EQ(stats["connsEstablishmentFailed"].Long(), 2);
    ASSERT_EQ(stats["connsEstablishmentSucceeded"].Long(), 0);
    ASSERT(readUntilClosed(direct));
    ASSERT(readUntilClosed(proxied));
}

TEST(AsioTransportLayer, SECLCountsEstablishmentOutcomes) {
    unittest::ServerParameterGuard limit{"ingressEstablishmentMaxPendingConnections", 1LL};
    SECLServer server;

    SyncClient established(server.port());
    ping(established);
    server.waitForStat("connsEstablishmentSucceeded", 1);

    asio::io_context ioContext;
    {
        asio::ip::tcp::socket abandoned(ioContext);
        abandoned.connect(asio::ip::tcp::endpoint(testHostAddr(), server.port()));
        server.waitForPendingEstablishment(1);
    }
    server.waitForStat("connsEstablishmentFailed", 1);

    auto pending = server.connectToMainPort(ioContext);
    server.waitForPendingEstablishment(1);
    auto rejected = server.connectToMainPort(ioContext);
    ASSERT(readUntilClosed(rejected));

    const auto stats = server.stats();
    ASSERT_EQ(stats["connsRejectedDueToMaxPendingEstablishment"].Long(), 1);
    ASSERT_EQ(stats["connsEstablishmentAdmitted"].Long(), 3);
    ASSERT_EQ(stats["connsEstablishmentSucceeded"].Long(), 1);
    ASSERT_EQ(stats["connsEstablishmentFailed"].Long(), 1);
    ASSERT_EQ(stats["connsPendingEstablishment"].Long(), 1);
    ASSERT_EQ(stats["establishmentTimeHistogram"]["totalCount"].Long(), 1);
}

TEST(AsioTransportLayer, SECLRefusesConnectionAtSessionLimitBeforeAdmission) {
    SECLServer server;
    AtomicWord<int> limitChecks{0};
    AtomicWord<bool> sessionStarted{false};
    server.fixture().sessionManager().setRefuseIfAtSessionLimit([&](const Session&, std::size_t) {
        limitChecks.fetchAndAdd(1);
        return true;
    });
    server.fixture().sessionManager().setOnStartSession(
        [&](test::SessionThread&) { sessionStarted.store(true); });

    asio::io_context ioContext;
    auto refused = server.connectToMainPort(ioContext);
    ASSERT(readUntilClosed(refused));
    ASSERT_EQ(limitChecks.load(), 1);
    ASSERT_FALSE(sessionStarted.load());
    // Never admitted, so never read from, and never handshaken.
    ASSERT_EQ(server.stat("connsEstablishmentAdmitted"), 0);
    ASSERT_EQ(server.stat("connsPendingEstablishment"), 0);
}

TEST(AsioTransportLayer, SECLEstablishesConnectionBelowSessionLimit) {
    SECLServer server;
    AtomicWord<int> limitChecks{0};
    server.fixture().sessionManager().setRefuseIfAtSessionLimit([&](const Session&, std::size_t) {
        limitChecks.fetchAndAdd(1);
        return false;
    });
    Notification<StatusWith<Message>> received;
    server.fixture().sessionManager().setOnStartSession([&](test::SessionThread& st) {
        st.schedule([&](auto& session) { received.set(session.sourceMessage()); });
    });

    SyncClient client(server.port());
    ping(client);
    ASSERT_OK(received.get().getStatus());
    ASSERT_EQ(limitChecks.load(), 1);
}

TEST(AsioTransportLayer, SECLRefusesProxiedConnectionAtSessionLimitBeforeProxyHeader) {
    SECLServer server(2);
    AtomicWord<bool> sessionStarted{false};
    server.fixture().sessionManager().setRefuseIfAtSessionLimit(
        [&](const Session&, std::size_t) { return true; });
    server.fixture().sessionManager().setOnStartSession(
        [&](test::SessionThread&) { sessionStarted.store(true); });

    asio::io_context ioContext;
    auto socket = server.connectToLoadBalancerPort(ioContext);
    ASSERT(readUntilClosed(socket));
    ASSERT_FALSE(sessionStarted.load());
    ASSERT_EQ(server.stat("connsEstablishmentAdmitted"), 0);
    ASSERT_EQ(server.stat("connsPendingEstablishment"), 0);
}

TEST(AsioTransportLayer, SECLCountsAdmittedSessionsUntilTheyStartOrFail) {
    SECLServer server;
    auto& sm = server.fixture().sessionManager();
    std::mutex mutex;
    std::vector<std::size_t> admittedNotStarted;
    sm.setRefuseIfAtSessionLimit([&](const Session&, std::size_t n) {
        std::lock_guard lk(mutex);
        admittedNotStarted.push_back(n);
        return false;
    });
    const auto lastCount = [&] {
        std::lock_guard lk(mutex);
        return admittedNotStarted.back();
    };
    Notification<StatusWith<Message>> received;
    sm.setOnStartSession([&](test::SessionThread& st) {
        st.schedule([&](auto& session) { received.set(session.sourceMessage()); });
    });

    asio::io_context ioContext;
    auto started = server.connectToMainPort(ioContext);
    server.waitForPendingEstablishment(1);
    ASSERT_EQ(lastCount(), 0);
    {
        auto abandoned = server.connectToMainPort(ioContext);
        server.waitForPendingEstablishment(2);
        ASSERT_EQ(lastCount(), 1);
    }
    server.waitForStat("connsEstablishmentFailed", 1);

    asio::write(started, asio::buffer(pingBytes()));
    ASSERT_OK(received.get().getStatus());
    server.waitForStat("connsEstablishmentSucceeded", 1);
    ASSERT_EQ(sm.numStartedAdmittedSessions(), 1);

    auto next = server.connectToMainPort(ioContext);
    server.waitForPendingEstablishment(1);
    ASSERT_EQ(lastCount(), 0);
}

// How a started session was classified, and on which thread it started.
struct StartedSession {
    std::string threadName;
    bool isConnectedToProxyUnixSocket;
    bool isConnectedToPriorityPort;
    bool isExempted;
};

// Records a StartedSession, checked against `exemptions`, for each session started.
class StartedSessions {
public:
    explicit StartedSessions(CIDRList exemptions) : _exemptions(std::move(exemptions)) {}

    void observe(test::MockSessionManager& sessionManager) {
        sessionManager.setOnStartSession([this](test::SessionThread& st) {
            std::lock_guard lk(_mutex);
            _started.push_back({std::string(getThreadName()),
                                st.session()->isConnectedToProxyUnixSocket(),
                                st.session()->isConnectedToPriorityPort(),
                                st.session()->isExemptedByCIDRList(_exemptions)});
            _count.fetchAndAdd(1);
            _count.notifyAll();
        });
    }

    StartedSession waitFor(int i) {
        for (int n = _count.load(); n <= i; n = _count.load()) {
            _count.wait(n);
        }
        std::lock_guard lk(_mutex);
        return _started[i];
    }

private:
    const CIDRList _exemptions;
    std::mutex _mutex;
    std::vector<StartedSession> _started;
    WaitableAtomic<int> _count{0};
};

CIDRList makeCIDRList(std::initializer_list<std::string> ranges) {
    CIDRList list;
    for (const auto& range : ranges) {
        list.push_back(uassertStatusOK(CIDR::parse(range)));
    }
    return list;
}

TEST(AsioTransportLayer, SECLProxiedConnectionIsNotExemptedByAddress) {
    // Matches both the proxy, which is the test's client, and the source in the header.
    const auto proxy = testHostName() + "/32";
    const std::string source = "192.168.0.1/32";
    unittest::ServerParameterGuard bypass{"ingressConnectionEstablishmentRateLimiterBypass",
                                          BSON("ranges" << BSON_ARRAY(proxy << source))};
    StartedSessions sessions(makeCIDRList({proxy, source}));
    SECLServer server(2, true);
    sessions.observe(server.fixture().sessionManager());

    asio::io_context ioContext;
    auto proxied = server.connectToLoadBalancerPort(ioContext);
    asio::write(proxied, asio::buffer(std::string(kProxyV1Header) + pingBytes()));
    const auto proxiedSession = sessions.waitFor(0);
    ASSERT_FALSE(proxiedSession.isExempted);
    ASSERT_FALSE(proxiedSession.isConnectedToPriorityPort);
    ASSERT_TRUE(proxiedSession.threadName.starts_with("listener-")) << proxiedSession.threadName;
    ASSERT_EQ(server.stat("connsEstablishmentExempted"), 0);

    SyncClient direct(server.port());
    ping(direct);
    const auto directSession = sessions.waitFor(1);
    ASSERT_TRUE(directSession.isExempted);
    ASSERT_TRUE(directSession.threadName.starts_with("listenerForPriority-"))
        << directSession.threadName;
    ASSERT_EQ(server.stat("connsEstablishmentExempted"), 1);
}

TEST(AsioTransportLayer, ProxiedConnectionIsExemptedBySourceWithoutSECL) {
    ScopedValueGuard<bool> secl{gSessionEstablishmentConcurrencyLimiterEnabled, false};
    ReservedPort reservedPort;
    auto options = defaultTLAOptions();
    options.loadBalancerPort = reservedPort.port();
    // Matches the source in the header, but not the proxy, which is the test's client.
    StartedSessions sessions(makeCIDRList({"192.168.0.1/32"}));
    TestFixture tf(options);
    sessions.observe(tf.sessionManager());

    asio::io_context ioContext;
    asio::ip::tcp::socket proxied(ioContext);
    proxied.connect(asio::ip::tcp::endpoint(testHostAddr(), *options.loadBalancerPort));
    asio::write(proxied, asio::buffer(std::string(kProxyV1Header) + pingBytes()));
    ASSERT_TRUE(sessions.waitFor(0).isExempted);
}

#ifdef __linux__
TEST(AsioTransportLayer, SECLOnlyPriorityProxyUnixSocketGivesPriority) {
    // Matches the source in the header from makeProxyV2Header().
    StartedSessions sessions(makeCIDRList({"127.0.0.1/32"}));
    SECLServer server(2, true);
    sessions.observe(server.fixture().sessionManager());

    asio::io_context ioContext;
    std::vector<asio::local::stream_protocol::socket> sockets;
    const auto connect = [&](int port) {
        auto& socket = sockets.emplace_back(server.connectToProxyUnixSocket(ioContext, port));
        asio::write(socket, asio::buffer(makeProxyV2Header(4) + pingBytes()));
    };

    connect(defaultTLAOptions().port);
    const auto normal = sessions.waitFor(0);
    ASSERT_TRUE(normal.isConnectedToProxyUnixSocket);
    ASSERT_FALSE(normal.isConnectedToPriorityPort);
    ASSERT_FALSE(normal.isExempted);

    connect(server.priorityPort());
    const auto priority = sessions.waitFor(1);
    ASSERT_TRUE(priority.isConnectedToProxyUnixSocket);
    ASSERT_TRUE(priority.isConnectedToPriorityPort);
    ASSERT_FALSE(priority.isExempted);
}
#endif  // __linux__

/* check that timeouts actually time out */
TEST(AsioTransportLayer, SourceSyncTimeoutTimesOut) {
    TestFixture tf;
    Notification<StatusWith<Message>> received;
    tf.sessionManager().setOnStartSession([&](test::SessionThread& st) {
        st.session()->setTimeout(Milliseconds{500});
        st.schedule([&](auto& session) { received.set(session.sourceMessage()); });
    });
    SyncClient conn(tf.tla().listenerMainPort());
    ASSERT_EQ(received.get().getStatus(), ErrorCodes::NetworkTimeout);
}

/**
 * Check that a ShutdownInProgress error returns when the ASIOReactorTimer is set after reactor
 * shutdown.
 */
TEST(AsioTransportLayer, UseTimerAfterReactorShutdown) {
    TestFixture tf;
    Notification<void> shutdown;
    auto reactor = tf.tla().getReactor(TransportLayer::kNewReactor);
    auto timer = reactor->makeTimer();
    auto reactorThread = stdx::thread([reactor, &shutdown] {
        LOGV2(9701500, "running reactor");
        reactor->run();
        LOGV2(9701501, "reactor stopped, draining");
        reactor->drain();
        LOGV2(9701502, "reactor drain complete");
        shutdown.set();
    });

    auto timer1 = timer->waitUntil(Date_t::now() + Seconds(5));
    std::move(timer1).get();
    LOGV2(9701503, "first timer fired");

    LOGV2(9701504, "shutting down reactor");
    reactor->stop();
    shutdown.get();

    LOGV2(9701505, "setting second timer");
    auto timer2 = timer->waitUntil(Date_t::now() + Seconds(5));
    ASSERT_EQ(std::move(timer2).getNoThrow().code(), ErrorCodes::ShutdownInProgress);
    LOGV2(9701506, "second timer fired");
    reactorThread.join();
}

/* check that timeouts don't time out unless there's an actual timeout */
TEST(AsioTransportLayer, SourceSyncTimeoutSucceeds) {
    TestFixture tf;
    Notification<StatusWith<Message>> received;
    tf.sessionManager().setOnStartSession([&](test::SessionThread& st) {
        st.session()->setTimeout(Milliseconds{500});
        st.schedule([&](auto& session) { received.set(session.sourceMessage()); });
    });
    SyncClient conn(tf.tla().listenerMainPort());
    ping(conn);  // This time we send a message
    ASSERT_OK(received.get().getStatus());
}

/**
 * Test that when the session is in restricted mode (pre-auth), messages with a size
 * larger than preAuthMaximumMessageSizeBytes are rejected with a ProtocolError.
 */
TEST(AsioTransportLayer, UnauthenticatedConnectionRejectsOversizedMessage) {
    // Set pre-auth max message size to a small value for testing (1024 bytes).
    // We also disable the post-header timeout to isolate message size validation.
    unittest::ServerParameterGuard maxSizeController{"preAuthMaximumMessageSizeBytes", 1024};

    TestFixture tf;
    Notification<StatusWith<Message>> received;
    tf.sessionManager().setOnStartSession([&](test::SessionThread& st) {
        st.schedule([&](auto& session) {
            session.setPreauthIngress(true);
            received.set(session.sourceMessage());
        });
    });

    SyncClient conn(tf.tla().listenerMainPort());

    const auto errorsBefore = getNetworkMetric("totalMessageSizeErrorPreAuth");

    static constexpr size_t kHeaderSize = sizeof(MSGHEADER::Value);
    // Claim a message size larger than our configured preAuthMaximumMessageSizeBytes (1024).
    static constexpr int32_t kOversizedMessageSize = 2048;

    char headerBuffer[kHeaderSize];
    MSGHEADER::View header(headerBuffer);
    header.setMessageLength(kOversizedMessageSize);
    header.setRequestMsgId(0);
    header.setResponseToMsgId(0);
    header.setOpCode(dbMsg);

    // Send the header with an oversized message length. The server should reject this
    // immediately after reading the header due to the pre-auth message size limit.
    auto ec = conn.write(headerBuffer, kHeaderSize);
    ASSERT_FALSE(ec) << errorMessage(ec);

    auto result = received.get();
    ASSERT_EQ(result.getStatus().code(), ErrorCodes::ProtocolError)
        << "Expected ProtocolError when message size exceeds preAuthMaximumMessageSizeBytes, got: "
        << result.getStatus();

    // Verify the pre-auth message size error metric was incremented.
    ASSERT_EQ(getNetworkMetric("totalMessageSizeErrorPreAuth"), errorsBefore + 1)
        << "totalMessageSizeErrorPreAuth metric should increment on oversized pre-auth message";
}

/**
 * Test that when the session is NOT in restricted mode (post-auth), messages larger than
 * preAuthMaximumMessageSizeBytes are allowed (up to MaxMessageSizeBytes).
 */
TEST(AsioTransportLayer, AuthenticatedConnectionAllowsLargerMessages) {
    // Set pre-auth max message size to a small value for testing (1024 bytes).
    const auto preAuthMaxMsgSize = 1024;
    unittest::ServerParameterGuard maxSizeController{"preAuthMaximumMessageSizeBytes",
                                                     preAuthMaxMsgSize};

    TestFixture tf;
    Notification<test::SessionThread*> mockSessionCreated;
    tf.sessionManager().setOnStartSession(
        [&](test::SessionThread& st) { mockSessionCreated.set(&st); });

    SyncClient conn(tf.tla().listenerMainPort());
    auto& st = *mockSessionCreated.get();

    const auto preAuthErrorsBefore = getNetworkMetric("totalMessageSizeErrorPreAuth");
    const auto postAuthErrorsBefore = getNetworkMetric("totalMessageSizeErrorPostAuth");

    Notification<StatusWith<Message>> done;
    st.schedule([&](auto& session) {
        session.setPreauthIngress(false);
        done.set(session.sourceMessage());
    });

    // Build and send a message that is larger than preAuthMaximumMessageSizeBytes (1024)
    // but valid for an authenticated connection.
    OpMsgBuilder builder;
    builder.setBody(BSON("ping" << 1 << "padding" << std::string(1024, 'x')));
    Message msg = builder.finish();
    msg.header().setResponseToMsgId(0);
    msg.header().setId(0);
    OpMsg::appendChecksum(&msg);

    // Verify the message size is larger than our configured pre-auth limit.
    ASSERT_GT(msg.size(), preAuthMaxMsgSize)
        << "Test message should be larger than preAuthMaximumMessageSizeBytes";

    auto ec = conn.write(msg.buf(), msg.size());
    ASSERT_FALSE(ec) << errorMessage(ec);

    // Should succeed since we're not in restricted mode.
    ASSERT_OK(done.get().getStatus()) << "Authenticated connections should accept messages larger "
                                         "than preAuthMaximumMessageSizeBytes";

    // Verify neither message size error metric was incremented.
    ASSERT_EQ(getNetworkMetric("totalMessageSizeErrorPreAuth"), preAuthErrorsBefore)
        << "totalMessageSizeErrorPreAuth should not increment for authenticated connections";
    ASSERT_EQ(getNetworkMetric("totalMessageSizeErrorPostAuth"), postAuthErrorsBefore)
        << "totalMessageSizeErrorPostAuth should not increment for valid messages";
}

/**
 * Test that pre-auth message size validation correctly accepts messages within the limit.
 */
TEST(AsioTransportLayer, UnauthenticatedConnectionAcceptsValidSizedMessage) {
    // Set pre-auth max message size large enough to accept our test message.
    unittest::ServerParameterGuard maxSizeController{"preAuthMaximumMessageSizeBytes", 16384};

    TestFixture tf;
    Notification<StatusWith<Message>> received;
    tf.sessionManager().setOnStartSession([&](test::SessionThread& st) {
        st.schedule([&](auto& session) {
            session.setPreauthIngress(true);
            received.set(session.sourceMessage());
        });
    });

    SyncClient conn(tf.tla().listenerMainPort());

    const auto errorsBefore = getNetworkMetric("totalMessageSizeErrorPreAuth");

    // Build and send a valid message smaller than preAuthMaximumMessageSizeBytes.
    OpMsgBuilder builder;
    builder.setBody(BSON("ping" << 1));
    Message msg = builder.finish();
    msg.header().setResponseToMsgId(0);
    msg.header().setId(0);
    OpMsg::appendChecksum(&msg);

    // Verify the message size is within our configured pre-auth limit.
    ASSERT_LT(msg.size(), 16384) << "Test message should be within preAuthMaximumMessageSizeBytes";

    auto ec = conn.write(msg.buf(), msg.size());
    ASSERT_FALSE(ec) << errorMessage(ec);

    // Should succeed since message is within the pre-auth limit.
    ASSERT_OK(received.get().getStatus())
        << "Pre-auth connections should accept messages within preAuthMaximumMessageSizeBytes";

    // Verify no error metrics were incremented.
    ASSERT_EQ(getNetworkMetric("totalMessageSizeErrorPreAuth"), errorsBefore)
        << "totalMessageSizeErrorPreAuth should not increment for valid-sized pre-auth messages";
}

TEST(AsioTransportLayer, IngressPhysicalNetworkMetricsTest) {
    Message req = []() {
        auto omb = OpMsgBuilder{};
        omb.setBody(BSON("ping" << 1));
        Message msg = omb.finish();
        msg.header().setResponseToMsgId(0);
        msg.header().setId(0);
        OpMsg::appendChecksum(&msg);
        return msg;
    }();

    Message resp = []() {
        auto omb = OpMsgBuilder{};
        omb.setBody(BSONObjBuilder{}.append("ok", 1).obj());
        return omb.finish();
    }();

    TestFixture tf;
    auto received = makePromiseFuture<Message>();
    auto responsed = makePromiseFuture<void>();

    tf.sessionManager().setOnStartSession([&](test::SessionThread& st) {
        st.schedule([&](auto& session) {
            received.promise.setFrom(session.sourceMessage());
            responsed.promise.setFrom(session.sinkMessage(resp));
        });
    });
    SyncClient conn(tf.tla().listenerMainPort());
    auto stats = test::NetworkConnectionStats::get(NetworkCounter::ConnectionType::kIngress);
    auto ec = conn.write(req.buf(), req.size());
    ASSERT_FALSE(ec) << errorMessage(ec);
    ASSERT_OK(received.future.getNoThrow());
    ASSERT_OK(responsed.future.getNoThrow());
    auto diff = test::NetworkConnectionStats::get(NetworkCounter::ConnectionType::kIngress)
                    .getDifference(stats);

    ASSERT_EQ(diff.physicalBytesIn, req.size());
    ASSERT_EQ(diff.physicalBytesOut, resp.size());
    // The transport layer should not increase the numRequests of network metrics.
    ASSERT_EQ(diff.numRequests, 0);
}

/** Switching from timeouts to no timeouts must reset the timeout to unlimited. */
TEST(AsioTransportLayer, SwitchTimeoutModes) {
    TestFixture tf;
    Notification<test::SessionThread*> mockSessionCreated;
    tf.sessionManager().setOnStartSession(
        [&](test::SessionThread& st) { mockSessionCreated.set(&st); });

    SyncClient conn(tf.tla().listenerMainPort());
    auto& st = *mockSessionCreated.get();

    {
        LOGV2(6109525, "The first message we source should time out");
        Notification<StatusWith<Message>> done;
        st.schedule([&](auto& session) {
            session.setTimeout(Milliseconds{500});
            done.set(session.sourceMessage());
        });
        ASSERT_EQ(done.get().getStatus(), ErrorCodes::NetworkTimeout);
        LOGV2(6109526, "timed out successfully");
    }
    {
        LOGV2(6109527, "Verify a message can be successfully received");
        Notification<StatusWith<Message>> done;
        st.schedule([&](auto& session) { done.set(session.sourceMessage()); });
        ping(conn);
        ASSERT_OK(done.get().getStatus());
    }
    {
        LOGV2(6109528, "Clear the timeout and verify reception of a late message.");
        Notification<StatusWith<Message>> done;
        st.schedule([&](auto& session) {
            LOGV2(6109529, "waiting for message without a timeout");
            session.setTimeout({});
            done.set(session.sourceMessage());
        });
        sleepFor(Seconds{1});
        ping(conn);
        ASSERT_OK(done.get().getStatus());
    }
}

class Acceptor {
public:
    struct Connection {
        template <typename Executor>
        explicit Connection(const Executor& executor) : socket(executor) {}
        asio::ip::tcp::socket socket;
    };

    explicit Acceptor(asio::io_context& ioCtx) : _ioCtx(ioCtx) {
        asio::ip::tcp::endpoint endpoint(testHostAddr(), 0);
        _acceptor.open(endpoint.protocol());
        _acceptor.set_option(asio::ip::tcp::acceptor::reuse_address(true));
        _acceptor.bind(endpoint);
        _acceptor.listen();
        LOGV2(6101600, "Acceptor: listening", "port"_attr = _acceptor.local_endpoint().port());

        _acceptLoop();
    }

    int port() const {
        return _acceptor.local_endpoint().port();
    }

    void setOnAccept(std::function<void(std::shared_ptr<Connection>)> cb) {
        _onAccept = std::move(cb);
    }

private:
    void _acceptLoop() {
        auto conn = std::make_shared<Connection>(_acceptor.get_executor());
        LOGV2(6101603, "Acceptor: await connection");
        _acceptor.async_accept(conn->socket, [this, conn](const asio::error_code& ec) {
            if (ec != asio::error_code{}) {
                LOGV2(6101605, "Accept", "error"_attr = errorCodeToStatus(ec));
            } else {
                if (_onAccept)
                    _onAccept(conn);
            }
            _acceptLoop();
        });
    }

    asio::io_context& _ioCtx;
    asio::ip::tcp::acceptor _acceptor{_ioCtx};
    std::function<void(std::shared_ptr<Connection>)> _onAccept;
};

/**
 * Create a connection and configure it with transport::tfo routines.
 */
class TfoClient {
public:
    explicit TfoClient(int port) {
        std::error_code ec;
        auto ep = asio::ip::tcp::endpoint(testHostAddr(), port);

        (void)_sock.open(ep.protocol(), ec);
        ASSERT_FALSE(ec) << errorMessage(ec);

        ec = tfo::initOutgoingSocket(_sock);
        ASSERT_FALSE(ec) << errorMessage(ec);

        _sock.non_blocking(true);
        (void)_sock.connect(ep, ec);
        ASSERT_FALSE(ec) << errorMessage(ec);
        LOGV2(7097407, "TFO client connected");
        _sock.non_blocking(false);
    }

    std::error_code write(const char* buf, size_t bufSize) {
        std::error_code ec;
        asio::write(_sock, asio::buffer(buf, bufSize), ec);
        return ec;
    }

private:
    asio::io_context _ctx{};
    AsioSession::GenericSocket _sock{_ctx};
};

void runTfoScenario(bool serverOn, bool clientOn, bool expectTfo) {
    if (auto err = tfo::ensureInitialized(true); !err.isOK()) {
        LOGV2(7097410, "Skipping: No TcpFastOpen", "error"_attr = err);
        return;
    }
    // Simulate a TFO system for which the initialization had produced the
    // specified configuration:
    auto passive = false;           // The TFO options were explicitly given
    auto initError = Status::OK();  // Initialization succeeded
    auto qSz = 20;                  // Queue depth
    auto config = tfo::setConfigForTest(passive, clientOn, serverOn, qSz, initError);

    auto extractTfoAccepted = [] {
        BSONObjBuilder bob;
        globalNetworkCounter().append(bob);
        auto obj = bob.obj();
        auto accepted = obj["tcpFastOpen"]["accepted"].numberInt();
        return std::pair{accepted, obj};
    };

    TestFixture tf;
    test::BlockingQueue<StatusWith<Message>> received;

    auto connectOnce = [&] {
        TfoClient conn(tf.tla().listenerMainPort());
        ping(conn);
        ASSERT_OK(received.pop().getStatus());
    };

    // Minimal test service. Consumes one `Message` from an incoming connection,
    // pushing it to the `received` queue.
    tf.sessionManager().setOnStartSession([&](test::SessionThread& st) {
        st.schedule([&](auto& session) { received.push(session.sourceMessage()); });
    });

    // Make one throwaway connection just to allow establishment of a TFO cookie.
    connectOnce();
    auto rec0 = extractTfoAccepted();
    connectOnce();
    auto rec1 = extractTfoAccepted();

    auto newTfos = rec1.first - rec0.first;
    if (newTfos != static_cast<int>(expectTfo)) {
        LOGV2_WARNING(8397800,
                      "In practice we sometimes do not get TFO when we expect to. "
                      "We are logging these events but not failing the test (See SERVER-83978)",
                      "serverOn"_attr = serverOn,
                      "clientOn"_attr = clientOn,
                      "expectTfo"_attr = expectTfo,
                      "rec0"_attr = rec0.second,
                      "rec1"_attr = rec1.second);
        // Only really asserting that we do not unexpectedly get TFO.
        ASSERT_LTE(newTfos, static_cast<int>(expectTfo));
    }
}

TEST(AsioTransportLayer, TcpFastOpenWithServerOffClientOff) {
    runTfoScenario(false, false, false);
}

TEST(AsioTransportLayer, TcpFastOpenWithServerOffClientOn) {
    runTfoScenario(false, true, false);
}

TEST(AsioTransportLayer, TcpFastOpenWithServerOnClientOn) {
    runTfoScenario(true, true, true);
}

TEST(AsioTransportLayer, TcpFastOpenWithServerOnClientOff) {
    runTfoScenario(true, false, false);
}

/**
 * Have `AsioTransportLayer` make a egress connection and observe behavior when
 * that connection is immediately reset by the peer. Test that if this happens
 * during the `AsioSession` constructor, that the thrown `asio::system_error`
 * is handled safely (translated to a Status holding a SocketException).
 */
TEST(AsioTransportLayer, EgressConnectionResetByPeerDuringSessionCtor) {
    // Under TFO, no SYN is sent until the client has data to send.  For this
    // test, we need the server to respond when the client hits the failpoint
    // in the AsioSession ctor. So we have to disable TFO.
    auto tfoConfig = tfo::setConfigForTest(0, 0, 0, 1024, Status::OK());

    // The `server` accepts connections, only to immediately reset them.
    TestFixture tf;
    asio::io_context ioContext;

    // `fp` pauses the `AsioSession` constructor immediately prior to its
    // `setsockopt` sequence, to allow time for the peer reset to propagate.
    auto fp = std::make_unique<FailPointEnableBlock>(
        "asioTransportLayerSessionPauseBeforeSetSocketOption");

    Acceptor server(ioContext);
    server.setOnAccept([&](std::shared_ptr<Acceptor::Connection> conn) {
        LOGV2(7598701, "waiting for the client to reach the fail-point");
        fp->wait();
        LOGV2(6101604, "handling a connection by resetting it");
        conn->socket.set_option(asio::socket_base::linger(true, 0));
        conn->socket.close();
        fp.reset();
    });
    test::JoinThread ioThread{[&] {
        ioContext.run();
    }};
    ScopeGuard ioContextStop = [&] {
        ioContext.stop();
    };

    LOGV2(6101602, "Connecting", "port"_attr = server.port());
    using namespace unittest::match;
    // On MacOS, calling `setsockopt` on a peer-reset connection yields an
    // `EINVAL`. On Linux and Windows, the `setsockopt` completes successfully.
    // Either is okay, but the `AsioSession` ctor caller is expected to handle
    // `asio::system_error` and convert it to `SocketException`.
    ASSERT_THAT(
        tf.tla()
            .connect({testHostName(), server.port()}, ConnectSSLMode::kDisableSSL, Seconds{10}, {})
            .getStatus(),
        StatusIs(AnyOf(Eq(ErrorCodes::SocketException), Eq(ErrorCodes::OK)), Any()));
}

/**
 * With no regard to mongo code, just check what the ASIO socket
 * implementation does in the reset connection scenario.
 */
TEST(AsioTransportLayer, ConfirmSocketSetOptionOnResetConnections) {
    asio::io_context ioContext;
    Acceptor server{ioContext};
    Notification<bool> accepted;
    Notification<bool> connected;
    Notification<boost::optional<std::error_code>> caught;
    server.setOnAccept([&](auto conn) {
        // onAccept callbacks can run before the client-side connect() call returns,
        // which means there's a race between this socket closing and connect()
        // returning. We use the connected flag to prevent the race.
        connected.get();
        conn->socket.set_option(asio::socket_base::linger(true, 0));
        conn->socket.close();
        sleepFor(Seconds{1});
        accepted.set(true);
    });
    test::JoinThread ioThread{[&] {
        ioContext.run();
    }};
    ScopeGuard ioContextStop = [&] {
        ioContext.stop();
    };
    test::JoinThread client{[&] {
        asio::ip::tcp::socket client{ioContext};
        client.connect(asio::ip::tcp::endpoint(testHostAddr(), server.port()));
        connected.set(true);
        accepted.get();
        // Just set any option and see what happens.
        try {
            client.set_option(asio::ip::tcp::no_delay(true));
            caught.set({});
        } catch (const std::system_error& e) {
            caught.set(e.code());
        }
    }};
    auto thrown = caught.get();
    LOGV2(6101610,
          "ASIO set_option response on peer-reset connection",
          "msg"_attr = fmt::format("{}", thrown ? thrown->message() : ""));
}

// TODO SERVER-97299: Remove this test in favor of
// ReactorTestFixture::testScheduleOnReactorAfterShutdownFails.
DEATH_TEST_REGEX(AsioTransportLayerDeathTest,
                 ScheduleOnReactorAfterShutdownFails,
                 "Shutdown in progress") {
    TestFixture tf;

    Notification<void> shutdown;
    auto reactor = tf.tla().getReactor(TransportLayer::kNewReactor);
    auto reactorThread = stdx::thread([reactor, &shutdown] {
        LOGV2(8703700, "running reactor");
        reactor->run();
        LOGV2(8703701, "reactor stopped, draining");
        reactor->drain();
        LOGV2(8703702, "reactor drain complete");
        shutdown.set();
    });
    Notification<void> firstTask;
    reactor->schedule([&](Status s) {
        LOGV2(8703703, "first task scheduled", "status"_attr = s);
        firstTask.set();
    });
    firstTask.get();

    LOGV2(8703704, "shutting down reactor");
    reactor->stop();
    shutdown.get();

    auto guaranteedReactor = makeGuaranteedExecutor(reactor);
    guaranteedReactor->schedule(
        [](Status s) { LOGV2(8703705, "task scheduled after stop", "status"_attr = s); });
    reactorThread.join();
}

class AsioTransportLayerWithServiceContextTest : public ServiceContextTest {
public:
    class ThreadCounter {
    public:
        std::function<stdx::thread(std::function<void()>)> makeSpawnFunc() {
            return [core = _core](std::function<void()> cb) {
                {
                    std::lock_guard lk(core->mutex);
                    ++core->created;
                    core->cv.notify_all();
                }
                return stdx::thread{[core, cb = std::move(cb)]() mutable {
                    {
                        std::lock_guard lk(core->mutex);
                        ++core->started;
                        core->cv.notify_all();
                    }
                    cb();
                }};
            };
        }

        int64_t created() const {
            std::lock_guard lk(_core->mutex);
            return _core->created;
        }

        int64_t started() const {
            std::lock_guard lk(_core->mutex);
            return _core->started;
        }

        template <typename Pred>
        void waitForStarted(const Pred& pred) const {
            std::unique_lock lk(_core->mutex);
            _core->cv.wait(lk, [&] { return pred(_core->started); });
        }

    private:
        struct Core {
            mutable std::mutex mutex;
            mutable stdx::condition_variable cv;
            int64_t created = 0;
            int64_t started = 0;
        };
        std::shared_ptr<Core> _core = std::make_shared<Core>();
    };

    void setUp() override {
        ServiceContextTest::setUp();
        auto* svcCtx = getServiceContext();
        svcCtx->getService()->setServiceEntryPoint(
            std::make_unique<test::ServiceEntryPointUnimplemented>());
        auto tl = makeTLA(std::make_unique<test::MockSessionManager>(onStartSession));
        svcCtx->setTransportLayerManager(
            std::make_unique<transport::TransportLayerManagerImpl>(std::move(tl)));
    }

    void tearDown() override {
        getServiceContext()->getTransportLayerManager()->shutdown();
        ServiceContextTest::tearDown();
    }

    AsioTransportLayer& tla() {
        auto tl = getServiceContext()->getTransportLayerManager()->getDefaultEgressLayer();
        return *checked_cast<AsioTransportLayer*>(tl);
    }
    /**
     * Passed to the MockSessionManager when it is created in setUp. By default does nothing.
     */
    std::function<void(test::SessionThread&)> onStartSession;
};

TEST_F(AsioTransportLayerWithServiceContextTest, TimerServiceDoesNotSpawnThreadsBeforeStart) {
    ThreadCounter counter;
    {
        AsioTransportLayer::TimerService service{{counter.makeSpawnFunc()}};
    }
    ASSERT_EQ(counter.created(), 0);
}

TEST_F(AsioTransportLayerWithServiceContextTest, TimerServiceOneShotStart) {
    ThreadCounter counter;
    AsioTransportLayer::TimerService service{{counter.makeSpawnFunc()}};
    service.start();
    LOGV2(5490004, "Awaiting timer thread start", "threads"_attr = counter.started());
    counter.waitForStarted([](auto n) { return n > 0; });
    LOGV2(5490005, "Awaited timer thread start", "threads"_attr = counter.started());

    service.start();
    service.start();
    service.start();
    ASSERT_EQ(counter.created(), 1) << "Redundant start should spawn only once";
}

TEST_F(AsioTransportLayerWithServiceContextTest, TimerServiceDoesNotStartAfterStop) {
    ThreadCounter counter;
    AsioTransportLayer::TimerService service{{counter.makeSpawnFunc()}};
    service.stop();
    service.start();
    ASSERT_EQ(counter.created(), 0) << "Stop then start should not spawn";
}

TEST_F(AsioTransportLayerWithServiceContextTest, TimerServiceCanStopMoreThanOnce) {
    // Verifying that it is safe to have multiple calls to `stop()`.
    {
        AsioTransportLayer::TimerService service;
        service.start();
        service.stop();
        service.stop();
    }
    {
        AsioTransportLayer::TimerService service;
        service.stop();
        service.stop();
    }
}

TEST_F(AsioTransportLayerWithServiceContextTest, TransportStartAfterShutDown) {
    tla().shutdown();
    ASSERT_EQ(tla().start(), TransportLayer::ShutdownStatus);
}

TEST_F(AsioTransportLayerWithServiceContextTest, AsyncConnectCountsFailedEgressResolutionAttempts) {
    otel::metrics::OtelMetricsCapturer capturer;

    auto reactor = tla().getReactor(TransportLayer::kNewReactor);
    stdx::thread reactorThread([&] {
        reactor->run();
        reactor->drain();
    });
    ScopeGuard stopReactor = [&] {
        reactor->stop();
        reactorThread.join();
    };

    // A name under the reserved ".invalid" TLD is guaranteed to fail resolution, so the connect
    // attempt fails without ever reaching TCP.
    HostAndPort unresolvable("does-not-exist.invalid", tla().listenerMainPort());
    auto session = tla()
                       .asyncConnect(unresolvable,
                                     ConnectSSLMode::kDisableSSL,
                                     reactor,
                                     Milliseconds{10 * 1000},
                                     std::make_shared<ConnectionMetrics>(
                                         getServiceContext()->getFastClockSource()),
                                     nullptr)
                       .getNoThrow();
    ASSERT_NOT_OK(session);

    // The resolution attempt is counted even though it failed.
    if (capturer.canReadMetrics()) {
        ASSERT_GE(capturer.readInt64Counter(MetricNames::kNetworkEgressResolutionOperations), 1);
    }
}

/** Exposes the members of `SyncAsioSession` that the tests below use. */
class TestSession : public SyncAsioSession {
public:
    using CommonAsioSession::getSocket;
    using CommonAsioSession::sourceProxyProtocolHeader;
    using SyncAsioSession::SyncAsioSession;
};

/**
 * Tests `sourceProxyProtocolHeader` on an ingress session over a TCP connection, both ends of which
 * belong to the test. The session's reads progress only when the test runs `ioContext()`, so the
 * test controls which bytes each read gets.
 */
class AsioSessionProxyHeaderTest : public AsioTransportLayerWithServiceContextTest {
public:
    static constexpr auto kNoEstablishmentDeadline = std::chrono::steady_clock::time_point::max();

    void setUp() override {
        AsioTransportLayerWithServiceContextTest::setUp();
        auto& socket = _sockets.serverSocket();
        const asio::generic::stream_protocol protocol(socket.local_endpoint().protocol());
        // On Windows, `native_handle_type` is a protocol-specific class rather than a plain
        // `SOCKET`, so the TCP handle must be explicitly converted to the generic one. Otherwise,
        // overload resolution silently picks the (context, endpoint) constructor instead.
        const AsioSession::GenericSocket::native_handle_type handle(socket.release());
        session = std::make_shared<TestSession>(
            &tla(), AsioSession::GenericSocket(ioContext(), protocol, handle), true);
    }

    asio::io_context& ioContext() {
        return _sockets.ioContext();
    }

    asio::ip::tcp::socket& clientSocket() {
        return _sockets.clientSocket();
    }

    /** Waits until at least `size` bytes are waiting to be read by the session. */
    void waitForBytes(size_t size) {
        while (session->getSocket().available() < size) {
            sleepFor(Milliseconds{1});
        }
    }

    /** Sends `bytes` to the session, and waits until they are all waiting to be read. */
    void send(std::string_view bytes) {
        const size_t before = session->getSocket().available();
        asio::write(clientSocket(), asio::buffer(bytes));
        waitForBytes(before + bytes.size());
    }

    /** Runs the session's IO until `future` is ready. */
    void runUntilReady(const Future<void>& future) {
        while (!future.isReady()) {
            ASSERT_NE(ioContext().run_one(), 0);
        }
    }

    /** Reads the PROXY header, and expects it to be `kProxyV1Header`. */
    void readHeader() {
        auto header = session->sourceProxyProtocolHeader(kNoEstablishmentDeadline);
        runUntilReady(header);
        ASSERT_OK(header.getNoThrow());
        ASSERT_EQ(session->getSourceRemoteEndpoint(), HostAndPort("192.168.0.1", 56324));
    }

    /** Expects the session's next message to be `expected`. */
    void assertReceives(std::string_view expected) {
        session->setTimeout(Milliseconds{10000});  // Fail rather than hang if bytes went missing.
        auto message = session->sourceMessage();
        ASSERT_OK(message.getStatus());
        ASSERT_EQ(std::string_view(message.getValue().buf(), message.getValue().size()), expected);
    }

    /** Expects the session to fail to read the PROXY header with `code`, and to end itself. */
    void assertHeaderFails(
        ErrorCodes::Error code,
        std::chrono::steady_clock::time_point deadline = kNoEstablishmentDeadline) {
        auto header = session->sourceProxyProtocolHeader(deadline);
        runUntilReady(header);
        ASSERT_EQ(header.getNoThrow().code(), code);

        char byte;
        std::error_code ec;
        (void)clientSocket().read_some(asio::buffer(&byte, 1), ec);
#ifdef _WIN32
        // On Windows, shutting down a socket that has unread data resets the connection.
        if (ec == asio::error::connection_reset) {
            return;
        }
#endif
        ASSERT_EQ(ec, asio::error::eof);
    }

    /**
     * Sends the header along with the first `sentWithHeader` bytes of a message, so that the
     * session reads them together. Then sends the rest of the message, and expects to receive all
     * of it.
     */
    void checkBytesAfterHeader(size_t sentWithHeader) {
        const auto ping = pingBytes();
        send(std::string(kProxyV1Header) + ping.substr(0, sentWithHeader));
        readHeader();
        send(ping.substr(sentWithHeader));
        assertReceives(ping);
    }

private:
    // Declared before `session`, so that `session` and its socket are destroyed before `_sockets`
    // destroys the socket's `io_context`.
    TCPSocketPair _sockets;

public:
    std::shared_ptr<TestSession> session;
};

// Verifies that when a read ends exactly at the end of the PROXY header, the session applies the
// header, and then reads the next message from the socket.
TEST_F(AsioSessionProxyHeaderTest, NothingAfterHeader) {
    checkBytesAfterHeader(0);
}

// Verifies that when the read that completes the PROXY header also gets the beginning of a message
// header, the session uses those bytes first, and then reads the rest of the message from the
// socket.
TEST_F(AsioSessionProxyHeaderTest, PartOfMessageHeaderAfterHeader) {
    checkBytesAfterHeader(10);
}

// Verifies that when the read that completes the PROXY header also gets a whole message, the
// session reads that message from the bytes it already received.
TEST_F(AsioSessionProxyHeaderTest, WholeMessageAfterHeader) {
    checkBytesAfterHeader(pingBytes().size());
}

// Verifies that when the PROXY header arrives across more than one read, the session keeps reading
// until it has the whole header, and then reads the message that followed it.
TEST_F(AsioSessionProxyHeaderTest, HeaderSplitAcrossReads) {
    send(kProxyV1Header.substr(0, 10));
    auto header = session->sourceProxyProtocolHeader(kNoEstablishmentDeadline);
    ioContext().poll();
    ASSERT_FALSE(header.isReady());

    // Don't `send()`: on Windows, the pending read might consume the bytes before `available()`
    // sees them.
    const auto ping = pingBytes();
    asio::write(clientSocket(), asio::buffer(std::string(kProxyV1Header.substr(10)) + ping));
    runUntilReady(header);
    ASSERT_OK(header.getNoThrow());
    ASSERT_EQ(session->getSourceRemoteEndpoint(), HostAndPort("192.168.0.1", 56324));
    assertReceives(ping);
}

// Verifies that an invalid PROXY header fails with `FailedToParse`, and that the session ends
// itself.
TEST_F(AsioSessionProxyHeaderTest, InvalidHeader) {
    send("GARBAGE\r\n");
    assertHeaderFails(ErrorCodes::FailedToParse);
}

// Verifies that a PROXY header larger than `kDefaultProxyProtocolHeaderReadSize`, the limit except
// on the proxy unix socket, fails with `FailedToParse`, and that the session ends itself.
TEST_F(AsioSessionProxyHeaderTest, HeaderTooLarge) {
    const auto header = makeProxyV2Header(1000);
    ASSERT_GT(header.size(), kDefaultProxyProtocolHeaderReadSize);
    send(header);
    assertHeaderFails(ErrorCodes::FailedToParse);
}

TEST_F(AsioSessionProxyHeaderTest, IncompleteHeaderTimesOutAtEstablishmentDeadline) {
    send(kProxyV1Header.substr(0, 10));
    assertHeaderFails(ErrorCodes::NetworkTimeout,
                      std::chrono::steady_clock::now() + std::chrono::milliseconds(200));
}

// TODO(SERVER-141372): Revisit this if a zero timeout no longer means "fail unconditionally"
TEST_F(AsioSessionProxyHeaderTest, ExpiredEstablishmentDeadlineFailsWithoutReading) {
    send(kProxyV1Header);
    auto header = session->sourceProxyProtocolHeader(std::chrono::steady_clock::now());
    // Ready without running any IO, so nothing was read.
    ASSERT_TRUE(header.isReady());
    ASSERT_EQ(header.getNoThrow().code(), ErrorCodes::NetworkTimeout);
}

#ifdef MONGO_CONFIG_SSL
// TODO SERVER-62035: enable the following on Windows.
#if MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_OPENSSL
TEST_F(AsioTransportLayerWithServiceContextTest, ShutdownDuringSSLHandshake) {
    /**
     * Creates a server and a client thread:
     * - The server listens for incoming connections, but doesn't participate in SSL handshake.
     * - The client connects to the server, and is configured to perform SSL handshake.
     * The server never writes on the socket in response to the handshake request, thus the
     client
     * should block until it is timed out.
     * The goal is to simulate a server crash, and verify the behavior of the client, during the
     * handshake process.
     */
    int port = tla().listenerMainPort();

    DBClientConnection conn;
    conn.setSoTimeout(1);  // 1 second timeout

    ClusterConnection clusterConnection;
    clusterConnection.targetedClusterConnectionString = ConnectionString::forLocal();
    clusterConnection.sslClusterPEMPayload = loadFile("jstests/libs/client.pem");

    TransientSSLParams transientParams(clusterConnection);

    ASSERT_THROWS_CODE(conn.connectNoHello({testHostName(), port}, std::move(transientParams)),
                       DBException,
                       ErrorCodes::HostUnreachable);
}

/**
 * Fixture whose ingress side ends sessions without ever speaking TLS, so that an egress TLS
 * handshake against the listener fails promptly.
 */
class AsioTransportLayerFailedSSLHandshakeTest : public AsioTransportLayerWithServiceContextTest {
public:
    void setUp() override {
        onStartSession = [](test::SessionThread& sessionThread) {
            sessionThread.schedule([](Session& session) { session.end(); });
        };
        AsioTransportLayerWithServiceContextTest::setUp();
    }
};

TEST_F(AsioTransportLayerFailedSSLHandshakeTest,
       AsyncConnectCountsFailedEgressSSLHandshakeAttempts) {
    otel::metrics::OtelMetricsCapturer capturer;

    auto reactor = tla().getReactor(TransportLayer::kNewReactor);
    stdx::thread reactorThread([&] {
        reactor->run();
        reactor->drain();
    });
    ScopeGuard stopReactor = [&] {
        reactor->stop();
        reactorThread.join();
    };

    ClusterConnection clusterConnection;
    clusterConnection.targetedClusterConnectionString = ConnectionString::forLocal();
    clusterConnection.sslClusterPEMPayload = loadFile("jstests/libs/client.pem");
    auto transientContext =
        uassertStatusOK(tla().createTransientSSLContext(TransientSSLParams(clusterConnection)));

    auto session = tla()
                       .asyncConnect({testHostName(), tla().listenerMainPort()},
                                     ConnectSSLMode::kEnableSSL,
                                     reactor,
                                     Milliseconds{10 * 1000},
                                     std::make_shared<ConnectionMetrics>(
                                         getServiceContext()->getFastClockSource()),
                                     std::move(transientContext))
                       .getNoThrow();
    ASSERT_NOT_OK(session);

    // The handshake attempt is counted even though it failed.
    if (capturer.canReadMetrics()) {
        ASSERT_GE(capturer.readInt64Counter(MetricNames::kNetworkEgressSSLOperations), 1);
    }
}
/**
 * Configures `sslGlobalParams` so that a server requires TLS, and so that clients present a
 * certificate, for the lifetime of this object.
 */
class ScopedRequireTLS {
public:
    ScopedRequireTLS() {
        const std::string kCAFile = "jstests/libs/ca.pem";
        const std::string kServerCertificateKeyFile = "jstests/libs/server_SAN.pem";
        const std::string kClientCertificateKeyFile = "jstests/libs/client.pem";
        _tempDir = test::copyCertsToTempDir(
            kCAFile, kServerCertificateKeyFile, kClientCertificateKeyFile, "rpc");

        sslGlobalParams.sslCAFile = kCAFile;
        sslGlobalParams.sslPEMKeyFile = kServerCertificateKeyFile;
        sslGlobalParams.sslMode.store(SSLParams::SSLModes::SSLMode_requireSSL);
        sslGlobalParams.sslClusterFile = kClientCertificateKeyFile;
    }

private:
    test::SSLGlobalParamsGuard _sslGlobalParamsGuard;
    std::unique_ptr<test::TempCertificatesDir> _tempDir;
};

/**
 * Fixture for tests around performing a TLS handshake. `serverHandshakeDone` can be used to be
 * notified when a handshake should have been completed.
 */
class AsioTransportLayerTLSHandshakeTest : public AsioTransportLayerWithServiceContextTest {
public:
    void setUp() override {
        onStartSession = [this](test::SessionThread& sessionThread) {
            sessionThread.schedule([this](Session& session) {
                // Calling sourceMessage triggers reading a message.
                ASSERT_OK(session.sourceMessage());
                if (serverHandshakeDone != nullptr) {
                    serverHandshakeDone->set();
                }
            });
        };
        AsioTransportLayerWithServiceContextTest::setUp();
    }

    /**
     * If set, this will be notified once the handshake should have completed.
     */
    std::unique_ptr<Notification<void>> serverHandshakeDone = nullptr;

private:
    ScopedRequireTLS _requireTLS;
};

/**
 * Returns a valid message that can be used with `say` on a new connection.
 */
Message pingMessage() {
    OpMsgBuilder builder;
    builder.setBody(BSON("ping" << 1));
    Message msg = builder.finish();
    msg.header().setResponseToMsgId(0);
    msg.header().setId(0);
    return msg;
}

TEST_F(AsioTransportLayerTLSHandshakeTest, SuccessfulHandshakes) {
    otel::metrics::OtelMetricsCapturer capturer;
    const int port = tla().listenerMainPort();

    // DBClientConnection handles SSL
    DBClientConnection conn;
    conn.setSoTimeout(1);

    Message msg = pingMessage();

    // The server's sourceMessage() triggers handshake on server side. We need to send a message
    // to guarantee that the handshake happens.
    serverHandshakeDone = std::make_unique<Notification<void>>();
    conn.connectNoHello({testHostName(), port}, /*transientSSLParams=*/{});
    conn.say(msg);
    serverHandshakeDone->get();
    conn.shutdown();
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Histogram(MetricNames::kIngressTLSHandshakeLatency).count, 1);
    }

    serverHandshakeDone = std::make_unique<Notification<void>>();
    conn.connectNoHello({testHostName(), port}, /*transientSSLParams=*/{});
    conn.say(msg);
    serverHandshakeDone->get();
    if (capturer.canReadMetrics()) {
        const otel::metrics::HistogramData histogramData =
            capturer.readInt64Histogram(MetricNames::kIngressTLSHandshakeLatency);
        EXPECT_EQ(histogramData.count, 2);
        // The recorded values are verified exactly, with a mocked tick source, in
        // ingress_handshake_metrics_test.cpp. This is only an order-of-magnitude sanity check
        // that the production call site records a plausible per-handshake duration in
        // microseconds (rather than e.g. raw ticks or an absolute timestamp), so it is
        // intentionally far above any latency reachable on a slow test host.
        EXPECT_LE(histogramData.sum, 20'000'000);
    }
}
class AsioSessionProxyHeaderTLSTest : public AsioSessionProxyHeaderTest {
private:
    ScopedRequireTLS _requireTLS;
};

// Verifies that when the read that completes the PROXY header also gets the beginning of a TLS
// ClientHello, the TLS handshake uses those bytes, and the session then reads the message sent over
// TLS.
TEST_F(AsioSessionProxyHeaderTLSTest, ClientHelloReadAlongWithHeader) {
    send(kProxyV1Header);
    asio::ssl::stream<asio::ip::tcp::socket> client(
        std::move(clientSocket()), *tla().sslContext()->egress, "");
    const auto ping = pingBytes();
    std::error_code clientError;
    stdx::thread clientThread([&] {
        client.handshake(asio::ssl::stream_base::client, clientError);
        if (!clientError) {
            asio::write(client, asio::buffer(ping), clientError);
        }
    });
    ScopeGuard joinClient([&] {
        session->end();  // Unblocks the client if the server failed.
        clientThread.join();
    });

    // Wait for the ClientHello, so that the session reads it along with the header.
    waitForBytes(kProxyV1Header.size() + 1);
    readHeader();
    assertReceives(ping);  // Performs the TLS handshake first.
    joinClient.dismiss();
    clientThread.join();
    ASSERT_FALSE(clientError) << clientError.message();
}

/** Fixture for TLS connections with SECL enabled. Records the session's peer info at start. */
class AsioTransportLayerSECLTLSTest : public AsioTransportLayerWithServiceContextTest {
public:
    void setUp() override {
        onStartSession = [this](test::SessionThread& sessionThread) {
            peerInfoAtStart.set(
                SSLPeerInfo::forSession(std::shared_ptr<const Session>(sessionThread.session())));
            sessionThread.schedule([this](Session& session) {
                if (waitForDataFirst) {
                    ASSERT_OK(session.waitForData());
                }
                received.set(session.sourceMessage());
            });
        };
        AsioTransportLayerWithServiceContextTest::setUp();
    }

    Notification<std::shared_ptr<const SSLPeerInfo>> peerInfoAtStart;
    Notification<StatusWith<Message>> received;
    /** Whether sessions call waitForData() before reading their first message. */
    bool waitForDataFirst = false;

private:
    unittest::ServerParameterGuard _featureFlag{"featureFlagSessionEstablishmentConcurrencyLimiter",
                                                true};
    ScopedValueGuard<bool> _secl{gSessionEstablishmentConcurrencyLimiterEnabled, true};
    ScopedRequireTLS _requireTLS;
};

TEST_F(AsioTransportLayerSECLTLSTest, HandshakeCompletesBeforeSessionStarts) {
    DBClientConnection conn;
    conn.setSoTimeout(10);
    conn.connectNoHello({testHostName(), tla().listenerMainPort()}, /*transientSSLParams=*/{});
    Message msg = pingMessage();
    conn.say(msg);

    const auto peerInfo = peerInfoAtStart.get();
    ASSERT(peerInfo);
    ASSERT(peerInfo->isTLS());
    ASSERT_OK(received.get().getStatus());
}

/**
 * The first 32 bytes of a TLS 1.2 ClientHello, which promises more than it delivers: a
 * record header, a handshake header, the client version, and part of the random.
 */
std::string makePartialClientHello() {
    using namespace std::literals::string_view_literals;
    std::string bytes(
        "\x16\x03\x01\x00\xC8"  // handshake record, TLS 1.0 record version, 200 bytes
        "\x01\x00\x00\xC4"      // ClientHello, 196 bytes
        "\x03\x03"sv);          // TLS 1.2
    bytes.append(21, '\x2A');
    return bytes;
}

TEST_F(AsioTransportLayerSECLTLSTest, PartialClientHelloTimesOut) {
    unittest::ServerParameterGuard timeout{"ingressEstablishmentTimeoutMillis", 200};
    asio::io_context ioContext;
    asio::ip::tcp::socket socket(ioContext);
    socket.connect(asio::ip::tcp::endpoint(testHostAddr(), tla().listenerMainPort()));
    // Enough to be classified as TLS, so the server waits in the TLS handshake.
    asio::write(socket, asio::buffer(makePartialClientHello()));

    ASSERT(readUntilClosed(socket));
    ASSERT_FALSE(peerInfoAtStart);
}

/**
 * A client's next layer that holds its writes until its next read or flush(), so what it
 * writes between reads reaches the server together.
 */
class CoalescingSocket : public asio::buffered_write_stream<asio::ip::tcp::socket&> {
public:
    using buffered_write_stream::buffered_write_stream;

    template <typename MutableBufferSequence>
    size_t read_some(const MutableBufferSequence& buffers, std::error_code& ec) {
        flush(ec);
        return ec ? 0 : buffered_write_stream::read_some(buffers, ec);
    }
};

#ifdef TLS1_3_VERSION
TEST_F(AsioTransportLayerSECLTLSTest, WaitForDataSeesMessageReadDuringHandshake) {
    waitForDataFirst = true;
    asio::io_context ioContext;
    asio::ip::tcp::socket socket(ioContext);
    socket.connect(asio::ip::tcp::endpoint(testHostAddr(), tla().listenerMainPort()));
    CoalescingSocket coalescing(socket);
    asio::ssl::stream<CoalescingSocket&> client(coalescing, *tla().sslContext()->egress, "");

    // With TLS 1.3, the client's Finished and the ping reach the server together, so the
    // server reads the ping while finishing the handshake. Under TLS 1.2 the client reads after its
    // Finished, so nothing would be coalesced.
    client.handshake(asio::ssl::stream_base::client);
    ASSERT_EQ(SSL_version(client.native_handle()), TLS1_3_VERSION);
    asio::write(client, asio::buffer(pingBytes()));
    coalescing.flush();

    auto opCtx = makeOperationContext();
    ASSERT(received.waitFor(opCtx.get(), Seconds(30))) << "waitForData() missed the message";
    ASSERT_OK(received.get().getStatus());
}
#endif  // TLS1_3_VERSION
#endif  // MONGO_CONFIG_SSL_PROVIDER == MONGO_CONFIG_SSL_PROVIDER_OPENSSL
#endif  // MONGO_CONFIG_SSL

#ifdef __linux__

/**
 * Creates a connection between a client and a server, then runs tests against the
 * `AsioNetworkingBaton` associated with the server-side of the connection (i.e., `Client`). The
 * client-side of this connection is associated with `_connThread`, and the server-side is wrapped
 * inside `_client`.
 */
class AsioNetworkingBatonTest : public ServiceContextTest {
public:
    /**
     * Emplaces a Promise with the first ingress session. Can optionally accept
     * further sessions, of which it takes co-ownership.
     */
    class FirstSessionManager : public SessionManager {
    public:
        explicit FirstSessionManager(Promise<std::shared_ptr<Session>> promise)
            : _promise(std::move(promise)) {}

        ~FirstSessionManager() override {
            _join();
        }

        void startSession(std::shared_ptr<Session> session) override {
            std::lock_guard lk{_mutex};
            _sessions.push_back(session);
            if (_promise) {
                _promise->emplaceValue(std::move(session));
                _promise.reset();
                return;
            }
            invariant(_allowMultipleSessions, "Unexpected multiple ingress sessions");
        }

        void endAllSessions(Client::TagMask tags) override {
            _join();
        }

        void endSessionByClient(Client*) override {}

        bool shutdown(Milliseconds) override {
            _join();
            return true;
        }

        size_t numOpenSessions() const override {
            std::lock_guard lk{_mutex};
            return _sessions.size();
        }

        void setAllowMultipleSessions() {
            _allowMultipleSessions = true;
        }

        std::vector<std::pair<SessionId, std::string>> getOpenSessionIDs() const override {
            return {};
        }

        void onLoadBalancerPeerSet(bool isLoadBalancerPeer) override {}

    private:
        void _join() {
            std::lock_guard lk{_mutex};
            _sessions.clear();
        }

        bool _allowMultipleSessions = false;
        mutable std::mutex _mutex;
        std::vector<std::shared_ptr<Session>> _sessions;
        boost::optional<Promise<std::shared_ptr<Session>>> _promise;
    };

    // Used for setting and canceling timers on the networking baton. Does not offer any timer
    // functionality, and is only used for its unique id.
    class DummyTimer final : public ReactorTimer {
    public:
        void cancel(const BatonHandle& baton = nullptr) override {
            MONGO_UNREACHABLE;
        }

        Future<void> waitUntil(Date_t timeout, const BatonHandle& baton = nullptr) override {
            MONGO_UNREACHABLE;
        }
    };

    virtual void configureSessionManager(FirstSessionManager& mgr) {}

    void setUp() override {
        ServiceContextTest::setUp();
        auto pf = makePromiseFuture<std::shared_ptr<Session>>();
        auto sessionManager = std::make_unique<FirstSessionManager>(std::move(pf.promise));
        configureSessionManager(*sessionManager);

        auto tl = makeTLA(std::move(sessionManager));
        const auto listenerPort = tl->listenerMainPort();

        auto* svcCtx = getServiceContext();
        svcCtx->getService()->setServiceEntryPoint(
            std::make_unique<test::ServiceEntryPointUnimplemented>());
        svcCtx->setTransportLayerManager(
            std::make_unique<transport::TransportLayerManagerImpl>(std::move(tl)));

        _connThread = std::make_unique<ConnectionThread>(listenerPort);
        _client = svcCtx->getService()->makeClient("NetworkBatonTest", pf.future.get());
    }

    void tearDown() override {
        _connThread.reset();
        getServiceContext()->getTransportLayerManager()->shutdown();
        ServiceContextTest::tearDown();
    }

    Client& client() {
        return *_client;
    }

    ConnectionThread& connection() {
        return *_connThread;
    }

    std::unique_ptr<ReactorTimer> makeDummyTimer() const {
        return std::make_unique<DummyTimer>();
    }

private:
    ServiceContext::UniqueClient _client;
    std::unique_ptr<ConnectionThread> _connThread;
};

class IngressAsioNetworkingBatonTest : public AsioNetworkingBatonTest {};

class EgressAsioNetworkingBatonTest : public AsioNetworkingBatonTest {
    void configureSessionManager(FirstSessionManager& mgr) override {
        mgr.setAllowMultipleSessions();
    }
};

// A `JoinThread` that waits for a ready signal from its underlying worker thread before returning
// from its constructor.
class MilestoneThread {
public:
    explicit MilestoneThread(std::function<void(Notification<void>&)> body)
        : _thread([this, body = std::move(body)]() mutable { body(_isReady); }) {
        _isReady.get();
    }

private:
    Notification<void> _isReady;
    test::JoinThread _thread;
};

TEST_F(IngressAsioNetworkingBatonTest, CanWait) {
    auto opCtx = client().makeOperationContext();
    BatonHandle baton = opCtx->getBaton();  // ensures the baton outlives its opCtx.

    auto netBaton = baton->networking();
    ASSERT(netBaton);
    ASSERT_TRUE(netBaton->canWait());

    opCtx.reset();  // detaches the baton, so it's no longer associated with an opCtx.
    ASSERT_FALSE(netBaton->canWait());
}

TEST_F(IngressAsioNetworkingBatonTest, MarkKillOnClientDisconnect) {
    auto opCtx = client().makeOperationContext();
    opCtx->markKillOnClientDisconnect();
    ASSERT_FALSE(opCtx->isKillPending());
    connection().wait();
    connection().close();

    // Once the connection is closed, `sleepFor` is expected to throw this exception.
    ASSERT_THROWS_CODE(opCtx->sleepFor(Seconds(5)), DBException, ErrorCodes::ClientDisconnect);
    ASSERT_EQ(opCtx->getKillStatus(), ErrorCodes::ClientDisconnect);
}

// The client's session is added to the baton's poll set when the baton first polls, not by
// `markKillOnClientDisconnect()`. A disconnect after that first poll still kills the operation.
TEST_F(IngressAsioNetworkingBatonTest, MarkKillOnClientDisconnectAfterBatonPolled) {
    auto opCtx = client().makeOperationContext();
    opCtx->markKillOnClientDisconnect();
    connection().wait();

    opCtx->sleepFor(Milliseconds(1));
    ASSERT_FALSE(opCtx->isKillPending());

    connection().close();
    ASSERT_THROWS_CODE(opCtx->sleepFor(Seconds(5)), DBException, ErrorCodes::ClientDisconnect);
    ASSERT_EQ(opCtx->getKillStatus(), ErrorCodes::ClientDisconnect);
}

TEST_F(IngressAsioNetworkingBatonTest, MarkKillOnClientDisconnectWhilePolling) {
    auto opCtx = client().makeOperationContext();
    opCtx->markKillOnClientDisconnect();
    connection().wait();

    test::JoinThread closer([&] {
        sleepFor(Milliseconds(100));
        connection().close();
    });
    ASSERT_THROWS_CODE(opCtx->sleepFor(Seconds(30)), DBException, ErrorCodes::ClientDisconnect);
    ASSERT_EQ(opCtx->getKillStatus(), ErrorCodes::ClientDisconnect);
}

TEST_F(IngressAsioNetworkingBatonTest, MarkKillOnClientDisconnectTwice) {
    auto opCtx = client().makeOperationContext();
    opCtx->markKillOnClientDisconnect();
    opCtx->markKillOnClientDisconnect();
    connection().wait();
    connection().close();

    ASSERT_THROWS_CODE(opCtx->sleepFor(Seconds(5)), DBException, ErrorCodes::ClientDisconnect);
}

// A disconnect is only noticed while the baton polls. An operation that never waits on its baton is
// not killed, and the next operation of the client does not inherit the request to kill.
TEST_F(IngressAsioNetworkingBatonTest, MarkKillOnClientDisconnectWithoutPolling) {
    {
        auto opCtx = client().makeOperationContext();
        opCtx->markKillOnClientDisconnect();
        ASSERT_FALSE(opCtx->isKillPending());
    }

    auto opCtx = client().makeOperationContext();
    connection().wait();
    connection().close();
    opCtx->sleepFor(Milliseconds(10));
    ASSERT_FALSE(opCtx->isKillPending());
}

TEST_F(IngressAsioNetworkingBatonTest, Schedule) {
    // Note that the baton runs all scheduled jobs on the main test thread, so it's safe to use
    // assertions inside tasks scheduled on the baton.
    auto opCtx = client().makeOperationContext();
    auto baton = opCtx->getBaton();

    // Schedules a task on the baton, runs `func`, and expects the baton to run the scheduled task
    // and provide it with the `expected` status.
    auto runTest = [&](Status expected, std::function<void()> func) {
        bool pending = true;
        baton->schedule([&](Status status) {
            ASSERT_EQ(status, expected);
            pending = false;
        });
        ASSERT_TRUE(pending);
        func();
        ASSERT_FALSE(pending);
    };

    // 1) Baton runs the scheduled task when current thread blocks on `opCtx`.
    runTest(Status::OK(), [&] { opCtx->sleepFor(Milliseconds(1)); });

    // 2) Baton must run pending tasks on detach.
    const Status detachedError{ErrorCodes::ShutdownInProgress, "Baton detached"};
    runTest(detachedError, [&] { opCtx.reset(); });

    // 3) A detached baton immediately runs scheduled tasks.
    bool pending = true;
    baton->schedule([&](Status status) {
        ASSERT_EQ(status, detachedError);
        pending = false;
    });
    ASSERT_FALSE(pending);
}

TEST_F(IngressAsioNetworkingBatonTest, AddAndRemoveSession) {
    auto opCtx = client().makeOperationContext();
    auto baton = opCtx->getBaton()->networking();

    auto session = client().session();
    auto future = baton->addSession(*session, NetworkingBaton::Type::In);
    ASSERT_TRUE(baton->cancelSession(*session));
    ASSERT_THROWS_CODE(future.get(), DBException, ErrorCodes::CallbackCanceled);

    // Canceling the same session again should not succeed
    ASSERT_FALSE(baton->cancelSession(*session));
}

TEST_F(IngressAsioNetworkingBatonTest, CancelUnknownSession) {
    auto opCtx = client().makeOperationContext();
    auto baton = opCtx->getBaton()->networking();

    auto session = client().session();
    ASSERT_FALSE(baton->cancelSession(*session));
}

TEST_F(IngressAsioNetworkingBatonTest, AddAndRemoveSessionWhileInPoll) {
    // Attempts to add and remove a session while the baton is polling. This, for example, could
    // happen on `mongos` while an operation is blocked, waiting for `AsyncDBClient` to create an
    // egress connection, and then the connection has to be ended for some reason before the baton
    // returns from polling.
    auto opCtx = client().makeOperationContext();
    Notification<bool> cancelSessionResult;
    Notification<bool> cancelSessionAgainResult;

    MilestoneThread thread([&](Notification<void>& isReady) {
        auto baton = opCtx->getBaton()->networking();
        auto session = client().session();

        FailPointEnableBlock fp("blockAsioNetworkingBatonBeforePoll");
        isReady.set();
        fp.wait();

        // This thread is an external observer to the baton, so the expected behavior is for
        // `cancelSession` to happen after `addSession`, and thus it must return `true`.
        baton->addSession(*session, NetworkingBaton::Type::In).getAsync([](Status) {});
        cancelSessionResult.set(baton->cancelSession(*session));
        // A second cancel should return false
        cancelSessionAgainResult.set(baton->cancelSession(*session));
    });

    ASSERT_TRUE(cancelSessionResult.get(opCtx.get()));
    ASSERT_FALSE(cancelSessionAgainResult.get(opCtx.get()));
}

TEST_F(IngressAsioNetworkingBatonTest, CancelSessionTwiceWhileInPoll) {
    // Exercises the case where we cancel the same session twice while blocked polling,
    // specifically in the case where we can't run any scheduled tasks in between the two
    // cancellations.
    unittest::threadAssertionMonitoredTest([&](unittest::ThreadAssertionMonitor& monitor) {
        auto opCtx = client().makeOperationContext();
        auto baton = opCtx->getBaton()->networking();
        auto session = client().session();

        std::vector<Future<void>> futures;
        futures.push_back(baton->addSession(*session, NetworkingBaton::Type::In));

        stdx::thread thread;
        {
            FailPointEnableBlock fp("blockAsioNetworkingBatonBeforePoll");

            thread = monitor.spawn([&] {
                auto clkSource = getServiceContext()->getPreciseClockSource();
                auto state = baton->run_until(clkSource, Date_t::max());
                ASSERT_EQ(state, Waitable::TimeoutState::NoTimeout);
            });

            fp.wait();

            // We should be able to cancel the session, but the second attempt should return false.
            ASSERT_TRUE(baton->cancelSession(*session));
            ASSERT_FALSE(baton->cancelSession(*session));

            // Try to cancel again after re-adding the timer.
            futures.push_back(baton->addSession(*session, NetworkingBaton::Type::In));
            ASSERT_TRUE(baton->cancelSession(*session));
            ASSERT_FALSE(baton->cancelSession(*session));
        }

        // Let the polling thread finish polling
        baton->notify();

        thread.join();

        // Cancel should still return false.
        ASSERT_FALSE(baton->cancelSession(*session));

        // Check the futures all resolved to cancellation errors
        for (auto& future : futures) {
            ASSERT_EQ(future.getNoThrow(), ErrorCodes::CallbackCanceled);
        }
    });
}

TEST_F(IngressAsioNetworkingBatonTest, WaitAndNotify) {
    // Exercises the underlying `wait` and `notify` functionality through `AsioNetworkingBaton::run`
    // and `AsioNetworkingBaton::schedule`, respectively. Here is how this is done: 1) The main
    // thread starts polling (from inside `run`) when waiting on the notification. 2) Once the main
    // thread is ready to poll, `thread` notifies it through `baton->schedule`. 3) `schedule` calls
    // into `notify` internally, which should interrupt the polling. 4) Once polling is interrupted,
    // `baton` runs the scheduled job and sets the notification.
    auto opCtx = client().makeOperationContext();

    Notification<void> notification;
    MilestoneThread thread([&](Notification<void>& isReady) {
        auto baton = opCtx->getBaton()->networking();
        FailPointEnableBlock fp("blockAsioNetworkingBatonBeforePoll");
        isReady.set();
        fp.wait();
        baton->schedule([&](Status) { notification.set(); });
    });

    notification.get(opCtx.get());
}

TEST_F(IngressAsioNetworkingBatonTest, NotifyDuringPollWithSessions) {
    // Exercises the interaction between `notify()` and polling, specifically in the case where the
    // notification occurs during polling. `thread` waits until polling has begun and then sends
    // a notification, while the main thread verifies that `run_until()` is interrupted. This
    // test covers the case where the baton has an active session, which may affect the mechanism
    // used for polling.
    auto opCtx = client().makeOperationContext();
    auto baton = opCtx->getBaton()->networking();
    auto clkSource = getServiceContext()->getPreciseClockSource();
    auto session = client().session();

    baton->addSession(*session, NetworkingBaton::Type::In).getAsync([](Status) {});

    MilestoneThread thread([&](Notification<void>& isReady) {
        FailPointEnableBlock fp("blockAsioNetworkingBatonBeforePoll");
        isReady.set();
        fp.wait();
        baton->notify();
    });

    const auto state = baton->run_until(clkSource, Date_t::max());
    ASSERT_EQ(state, Waitable::TimeoutState::NoTimeout);
}

TEST_F(IngressAsioNetworkingBatonTest, NotifyDuringPollNoSessions) {
    // Exercises the interaction between `notify()` and polling, specifically in the case where the
    // notification occurs during polling. `thread` waits until polling has begun and then sends
    // a notification, while the main thread verifies that `run_until()` is interrupted. This test
    // covers the case where the baton has no active sessions, which may affect the mechanism used
    // for polling.
    auto opCtx = client().makeOperationContext();
    auto baton = opCtx->getBaton()->networking();
    auto clkSource = getServiceContext()->getPreciseClockSource();

    MilestoneThread thread([&](Notification<void>& isReady) {
        FailPointEnableBlock fp("blockAsioNetworkingBatonBeforePoll");
        isReady.set();
        fp.wait();
        baton->notify();
    });

    const auto state = baton->run_until(clkSource, Date_t::max());
    ASSERT_EQ(state, Waitable::TimeoutState::NoTimeout);
}

TEST_F(IngressAsioNetworkingBatonTest, NotifyBeforePollWithSessions) {
    // Exercises the interaction between `notify()` and polling in the case where the notification
    // occurs outside of polling. This test covers the case where the baton has active sessions,
    // which is a slightly different codepath from the no sessions case.
    auto opCtx = client().makeOperationContext();
    auto baton = opCtx->getBaton()->networking();
    auto clkSource = getServiceContext()->getPreciseClockSource();
    auto session = client().session();

    baton->addSession(*session, NetworkingBaton::Type::In).getAsync([](Status) {});

    // Notification prevents timeout
    baton->notify();
    auto state = baton->run_until(clkSource, Date_t::max());
    ASSERT_EQ(state, Waitable::TimeoutState::NoTimeout);

    // No pre-existing notification yields a timeout
    state = baton->run_until(clkSource, clkSource->now() + Milliseconds(1));
    ASSERT_EQ(state, Waitable::TimeoutState::Timeout);
}

TEST_F(IngressAsioNetworkingBatonTest, NotifyBeforePollNoSessions) {
    // Exercises the interaction between `notify()` and polling in the case where the notification
    // occurs outside of polling. This test covers the case where the baton has no active sessions,
    // which is a slightly different codepath from the case where it has active sessions.
    auto opCtx = client().makeOperationContext();
    auto baton = opCtx->getBaton()->networking();
    auto clkSource = getServiceContext()->getPreciseClockSource();

    // Notification prevents timeout
    baton->notify();
    auto state = baton->run_until(clkSource, Date_t::max());
    ASSERT_EQ(state, Waitable::TimeoutState::NoTimeout);

    // No pre-existing notification yields a timeout
    state = baton->run_until(clkSource, clkSource->now() + Milliseconds(1));
    ASSERT_EQ(state, Waitable::TimeoutState::Timeout);
}

void blockIfBatonPolls(Client& client,
                       std::function<void(const BatonHandle&, Notification<void>&)> modifyBaton) {
    Notification<void> notification;
    auto opCtx = client.makeOperationContext();

    FailPointEnableBlock fp("blockAsioNetworkingBatonBeforePoll");

    modifyBaton(opCtx->getBaton(), notification);

    // This will internally call into `AsioNetworkingBaton::run()`, which will block forever (since
    // the failpoint is enabled) if the baton starts polling.
    notification.get(opCtx.get());
}

TEST_F(IngressAsioNetworkingBatonTest, BatonWithPendingTasksNeverPolls) {
    blockIfBatonPolls(client(), [](const BatonHandle& baton, Notification<void>& notification) {
        baton->schedule([&](Status) { notification.set(); });
    });
}

TEST_F(IngressAsioNetworkingBatonTest, BatonWithAnExpiredTimerNeverPolls) {
    auto timer = makeDummyTimer();
    auto clkSource = getServiceContext()->getPreciseClockSource();

    // Use the ReactorTimer-accepting overload of waitUntil
    blockIfBatonPolls(client(), [&](const BatonHandle& baton, Notification<void>& notification) {
        // Batons use the precise clock source internally. We use the current time (i.e., `now()`)
        // as the deadline to schedule an expired timer on the baton.
        baton->networking()->waitUntil(*timer, clkSource->now()).getAsync([&](Status) {
            notification.set();
        });
    });
    // Do the same but with the CancellationToken-accepting overload of waitUntil
    blockIfBatonPolls(client(), [&](const BatonHandle& baton, Notification<void>& notification) {
        baton->networking()
            ->waitUntil(clkSource->now(), CancellationToken::uncancelable())
            .getAsync([&](Status) { notification.set(); });
    });
}

TEST_F(IngressAsioNetworkingBatonTest, WaitUntilWithUncancellableTokenFiresAtDeadline) {
    auto opCtx = client().makeOperationContext();
    auto baton = opCtx->getBaton()->networking();
    auto deadline = Date_t::now() + Milliseconds(10);
    auto fut = baton->waitUntil(deadline, CancellationToken::uncancelable());
    // We expect this assertion to be evaluated before the deadline is reached.
    ASSERT_FALSE(fut.isReady());
    // Now wait until we reach the deadline. Since we wait on the baton's associated
    // opCtx, the baton's run() function should be invoked, and the
    // baton should be woken up to fire the timer and ready `fut` at the deadline.
    ASSERT_EQ(fut.getNoThrow(opCtx.get()), Status::OK());
}

TEST_F(IngressAsioNetworkingBatonTest, WaitUntilWithCanceledTokenIsCanceled) {
    CancellationSource source;
    auto token = source.token();
    auto opCtx = client().makeOperationContext();
    auto baton = opCtx->getBaton()->networking();
    auto fut = baton->waitUntil(Date_t::now() + Seconds(10), token);
    ASSERT_FALSE(fut.isReady());
    source.cancel();
    auto expectedError = Status{ErrorCodes::CallbackCanceled, "Baton wait canceled"};
    ASSERT_EQ(fut.getNoThrow(opCtx.get()), expectedError);
}

TEST_F(IngressAsioNetworkingBatonTest, NotifyInterruptsRunUntilBeforeTimeout) {
    auto opCtx = client().makeOperationContext();
    MilestoneThread thread([&](Notification<void>& isReady) {
        auto baton = opCtx->getBaton();
        FailPointEnableBlock fp("blockAsioNetworkingBatonBeforePoll");
        isReady.set();
        fp.wait();
        baton->notify();
    });

    auto clkSource = getServiceContext()->getPreciseClockSource();
    const auto state = opCtx->getBaton()->run_until(clkSource, Date_t::max());
    ASSERT(state == Waitable::TimeoutState::NoTimeout);
}

TEST_F(IngressAsioNetworkingBatonTest, RunUntilProperlyTimesout) {
    auto opCtx = client().makeOperationContext();
    auto clkSource = getServiceContext()->getPreciseClockSource();
    const auto state = opCtx->getBaton()->run_until(clkSource, clkSource->now() + Milliseconds(1));
    ASSERT(state == Waitable::TimeoutState::Timeout);
}

TEST_F(IngressAsioNetworkingBatonTest, AddAndRemoveTimer) {
    auto opCtx = client().makeOperationContext();
    auto baton = opCtx->getBaton()->networking();

    auto timer = makeDummyTimer();
    baton->waitUntil(*timer, Date_t::max()).getAsync([](Status) {});

    ASSERT_TRUE(baton->cancelTimer(*timer));

    // Canceling the same timer again should not succeed
    ASSERT_FALSE(baton->cancelTimer(*timer));
}

TEST_F(IngressAsioNetworkingBatonTest, CancelUnknownTimer) {
    auto opCtx = client().makeOperationContext();
    auto baton = opCtx->getBaton()->networking();

    auto timer = makeDummyTimer();
    ASSERT_FALSE(baton->cancelTimer(*timer));
}

TEST_F(IngressAsioNetworkingBatonTest, CancelTimerAfterDetach) {
    bool continuationRan = false;
    auto opCtx = client().makeOperationContext();
    auto baton = opCtx->getBaton()->networking();

    auto timer = makeDummyTimer();
    baton->waitUntil(*timer, Date_t::max())
        .getAsync([baton, timer = std::move(timer), &continuationRan](Status status) {
            ASSERT_THAT(
                status,
                unittest::match::StatusIs(unittest::match::Eq(ErrorCodes::ShutdownInProgress),
                                          unittest::match::Any()));
            ASSERT_FALSE(baton->cancelTimer(*timer));
            continuationRan = true;
        });

    // opCtx destruction will detach the baton, which will forcibly cancel the timer and run its
    // continuation inline.
    opCtx = {};
    ASSERT(continuationRan);
}

TEST_F(IngressAsioNetworkingBatonTest, AddAndRemoveTimerWhileInPoll) {
    auto opCtx = client().makeOperationContext();
    Notification<bool> cancelTimerResult;

    MilestoneThread thread([&](Notification<void>& isReady) {
        auto baton = opCtx->getBaton()->networking();

        FailPointEnableBlock fp("blockAsioNetworkingBatonBeforePoll");
        isReady.set();
        fp.wait();

        // This thread is an external observer to the baton, so the expected behavior is for
        // `cancelTimer` to happen after `waitUntil`, thus canceling the timer must return `true`.
        auto timer = makeDummyTimer();
        baton->waitUntil(*timer, Date_t::max()).getAsync([](Status) {});
        cancelTimerResult.set(baton->cancelTimer(*timer));
    });

    ASSERT_TRUE(cancelTimerResult.get(opCtx.get()));
}

TEST_F(IngressAsioNetworkingBatonTest, CancelTimerTwiceWhileInPoll) {
    // Exercises the case where we cancel the same timer twice while blocked polling,
    // specifically in the case where we can't run any scheduled tasks in between the two
    // cancellations.
    unittest::threadAssertionMonitoredTest([&](unittest::ThreadAssertionMonitor& monitor) {
        auto opCtx = client().makeOperationContext();
        auto baton = opCtx->getBaton()->networking();
        auto timer = makeDummyTimer();

        std::vector<Future<void>> futures;
        futures.push_back(baton->waitUntil(*timer, Date_t::max()));

        stdx::thread thread;
        {
            FailPointEnableBlock fp("blockAsioNetworkingBatonBeforePoll");

            thread = monitor.spawn([&] {
                auto clkSource = getServiceContext()->getPreciseClockSource();
                auto state = baton->run_until(clkSource, Date_t::max());
                ASSERT_EQ(state, Waitable::TimeoutState::NoTimeout);
            });

            fp.wait();

            // We should be able to cancel the timer. A second attempt should return false
            ASSERT_TRUE(baton->cancelTimer(*timer));
            ASSERT_FALSE(baton->cancelTimer(*timer));

            // Try to cancel again after re-adding the timer
            futures.push_back(baton->waitUntil(*timer, Date_t::max()));
            ASSERT_TRUE(baton->cancelTimer(*timer));
            ASSERT_FALSE(baton->cancelTimer(*timer));
        }

        // Let the polling thread finish polling
        baton->notify();

        thread.join();

        // We should still get false from cancel
        ASSERT_FALSE(baton->cancelTimer(*timer));

        // Check the futures resolved to cancellation errors
        for (auto& future : futures) {
            ASSERT_EQ(future.getNoThrow(), ErrorCodes::CallbackCanceled);
        }
    });
}

using IngressAsioNetworkingBatonTestDeathTest = IngressAsioNetworkingBatonTest;
DEATH_TEST_F(IngressAsioNetworkingBatonTestDeathTest, AddAnAlreadyAddedSession, "invariant") {
    auto opCtx = client().makeOperationContext();
    auto baton = opCtx->getBaton()->networking();
    auto session = client().session();

    baton->addSession(*session, NetworkingBaton::Type::In).getAsync([](Status) {});
    baton->addSession(*session, NetworkingBaton::Type::In).getAsync([](Status) {});
}

class EgressSessionWithScopedReactor {
public:
    EgressSessionWithScopedReactor(ServiceContext* sc)
        : _sc(sc),
          _reactor(sc->getTransportLayerManager()->getDefaultEgressLayer()->getReactor(
              TransportLayer::kNewReactor)),
          _reactorThread([&] { _reactor->run(); }),
          _session(_makeEgressSession()) {}

    ~EgressSessionWithScopedReactor() {
        _reactor->stop();
        _reactorThread.join();
    }

    std::shared_ptr<Session>& session() {
        return _session;
    }

private:
    std::shared_ptr<Session> _makeEgressSession() {
        auto tla = checked_cast<AsioTransportLayer*>(
            _sc->getTransportLayerManager()->getDefaultEgressLayer());

        HostAndPort localTarget(testHostName(), tla->listenerMainPort());

        return _sc->getTransportLayerManager()
            ->getDefaultEgressLayer()
            ->asyncConnect(localTarget,
                           ConnectSSLMode::kGlobalSSLMode,
                           _reactor,
                           Milliseconds{500},
                           std::make_shared<ConnectionMetrics>(_sc->getFastClockSource()),
                           nullptr)
            .get();
    }

    ServiceContext* _sc;
    ReactorHandle _reactor;
    stdx::thread _reactorThread;
    std::shared_ptr<Session> _session;
};

// This could be considered a test for either `AsioSession` or `AsioNetworkingBaton`, as it's
// testing the interaction between the two when `AsioSession` calls `addSession` and
// `cancelAsyncOperations` on the networking baton. This is currently added to the
// `EgressAsioNetworkingBatonTest` fixture to utilize the existing infrastructure.
TEST_F(EgressAsioNetworkingBatonTest, CancelAsyncOperationsInterruptsOngoingOperations) {
    EgressSessionWithScopedReactor es(getGlobalServiceContext());

    MilestoneThread thread([&](Notification<void>& isReady) {
        // Blocks the main thread as it schedules an opportunistic read, but before it starts
        // polling on the networking baton. Then it cancels the operation before unblocking the main
        // thread.
        FailPointEnableBlock fp("asioTransportLayerBlockBeforeOpportunisticRead");
        isReady.set();
        fp.wait();
        es.session()->cancelAsyncOperations();
    });

    auto opCtx = client().makeOperationContext();
    ASSERT_THROWS_CODE(es.session()->asyncSourceMessage(opCtx->getBaton()).get(),
                       DBException,
                       ErrorCodes::CallbackCanceled);
}

TEST_F(EgressAsioNetworkingBatonTest, AsyncOpsMakeProgressWhenSessionAddedToDetachedBaton) {
    EgressSessionWithScopedReactor es(getGlobalServiceContext());

    Notification<void> ready;
    auto opCtx = client().makeOperationContext();

    test::JoinThread thread([&] {
        auto baton = opCtx->getBaton();
        ready.get();
        es.session()->asyncSourceMessage(baton).ignoreValue().getAsync(
            [session = es.session()](Status) {
                // Capturing `session` is necessary as parts of this continuation run at fixture
                // destruction.
            });
    });

    FailPointEnableBlock fp("asioTransportLayerBlockBeforeAddSession");
    ready.set();
    fp.wait();

    // Destroying the `opCtx` results in detaching the baton. At this point, the thread running
    // `asyncSourceMessage` has acquired the mutex that orders asynchronous operations (i.e.,
    // `asyncOpMutex`) and is blocked by `fp`. Once we return from this function, that thread is
    // unblocked and will run `Baton::addSession` on a detached baton.
    opCtx.reset();
}

class NetworkOperationTest : public AsioNetworkingBatonTest {};

/**
 * Creates a connection and interrupts the server side while it awaits the second half of a message.
 * The expected behavior for the server thread is to continue picking up data from the wire after
 * receiving the interruption.
 */
TEST_F(NetworkOperationTest, InterruptDuringRead) {
    connection().wait();

    auto pf = makePromiseFuture<Message>();
    test::JoinThread serverThread([&] { pf.promise.setFrom(client().session()->sourceMessage()); });

    auto msg = [] {
        OpMsgRequest request;
        request.body = BSON("ping" << 1 << "$db"
                                   << "admin");
        auto msg = request.serialize();
        msg.header().setResponseToMsgId(0);
        return msg;
    }();

    const auto kChunkSize = msg.size() / 2;
    connection().socket().send(msg.buf(), kChunkSize, "sending the first batch");
    // Wait before signaling to make it more likely for the server thread to be waiting for the next
    // batch while receiving the interruption signal.
    sleepFor(Milliseconds(10));
    pthread_kill(serverThread.native_handle(), SIGRTMIN);
    connection().socket().send(msg.buf() + kChunkSize, msg.size() - kChunkSize, "sending the rest");

    auto received = pf.future.get();
    ASSERT_EQ(received.opMsgDebugString(), msg.opMsgDebugString());
}

#endif  // __linux__

class MockSessionManagerCommonWithHook : public MockSessionManagerCommon {
public:
    using MockSessionManagerCommon::MockSessionManagerCommon;
    using OnStartSessionFn = std::function<void(std::shared_ptr<Session>)>;

    void startSession(std::shared_ptr<Session> session) override {
        MockSessionManagerCommon::startSession(session);
        if (_onStartSession)
            _onStartSession(std::move(session));
    }

    void setOnStartSession(OnStartSessionFn cb) {
        _onStartSession = std::move(cb);
    }

private:
    OnStartSessionFn _onStartSession;
};

class AsioTransportLayerWithMockSessionManagerCommonTest : public ServiceContextTest {
public:
    void setUp() override {
        ServiceContextTest::setUp();
        auto* svcCtx = getServiceContext();
        svcCtx->getService()->setServiceEntryPoint(
            std::make_unique<test::ServiceEntryPointUnimplemented>());
        auto sm = std::make_unique<MockSessionManagerCommonWithHook>(svcCtx);
        _sessionManager = sm.get();
        auto tla = makeTLA(std::move(sm));
        _listenerPort = tla->listenerMainPort();
        svcCtx->setTransportLayerManager(
            std::make_unique<TransportLayerManagerImpl>(std::move(tla)));
    }

    void tearDown() override {
        getServiceContext()->getTransportLayerManager()->shutdown();
        ServiceContextTest::tearDown();
    }

    MockSessionManagerCommonWithHook& sessionManager() {
        return *_sessionManager;
    }

    int listenerPort() const {
        return _listenerPort;
    }

    /**
     * Returns a session accepted on the main port with the load balancer failpoint active,
     * simulating a load-balanced connection for setIsLoadBalancerPeer tests.
     */
    std::shared_ptr<Session> makeLoadBalancedSession() {
        Notification<std::shared_ptr<Session>> sessionCreated;
        sessionManager().setOnStartSession(
            [&](std::shared_ptr<Session> session) { sessionCreated.set(std::move(session)); });
        auto connectThread = std::make_shared<ConnectionThread>(listenerPort(), &setNoLinger);
        _connectThreads.push_back(std::move(connectThread));

        auto session = sessionCreated.get();
        clientIsConnectedToLoadBalancerPort.setMode(FailPoint::alwaysOn);
        return session;
    }

    void tearDownLoadBalancedSessions() {
        clientIsConnectedToLoadBalancerPort.setMode(FailPoint::off);
        for (auto& t : _connectThreads)
            t->wait();
        _connectThreads.clear();
    }

private:
    MockSessionManagerCommonWithHook* _sessionManager = nullptr;
    int _listenerPort = 0;
    std::vector<std::shared_ptr<ConnectionThread>> _connectThreads;
};

/**
 * setIsLoadBalancerPeer tracks whether the session is a load balancer peer, and increments and
 * decrements the number of load balancer sessions in the session manager accordingly.
 */
TEST_F(AsioTransportLayerWithMockSessionManagerCommonTest, SetIsLoadBalancerPeerBasic) {
    auto session = makeLoadBalancedSession();
    ON_BLOCK_EXIT([&] { tearDownLoadBalancedSessions(); });

    ASSERT_FALSE(session->isLoadBalancerPeer());
    ASSERT_EQ(sessionManager().getSessionStats().numLoadBalancedSessions, 0);

    session->setIsLoadBalancerPeer(true);
    ASSERT_TRUE(session->isLoadBalancerPeer());
    ASSERT_TRUE(session->bindsToOperationState());
    ASSERT_EQ(sessionManager().getSessionStats().numLoadBalancedSessions, 1);

    session->setIsLoadBalancerPeer(false);
    ASSERT_FALSE(session->isLoadBalancerPeer());
    ASSERT_FALSE(session->bindsToOperationState());
    ASSERT_EQ(sessionManager().getSessionStats().numLoadBalancedSessions, 0);
}

/**
 * setIsLoadBalancerPeer is idempotent: calling it with the same value multiple times does not
 * change the load balanced session count.
 */
TEST_F(AsioTransportLayerWithMockSessionManagerCommonTest, SetIsLoadBalancerPeerIsIdempotent) {
    auto session = makeLoadBalancedSession();
    ON_BLOCK_EXIT([&] { tearDownLoadBalancedSessions(); });

    session->setIsLoadBalancerPeer(true);
    session->setIsLoadBalancerPeer(true);
    ASSERT_EQ(sessionManager().getSessionStats().numLoadBalancedSessions, 1);

    session->setIsLoadBalancerPeer(false);
    session->setIsLoadBalancerPeer(false);
    ASSERT_EQ(sessionManager().getSessionStats().numLoadBalancedSessions, 0);
}

/**
 * setIsLoadBalancerPeer rejects a connection claiming to be from a load balancer when the session
 *  was not accepted on the load balancer port.
 */
DEATH_TEST(AsioSessionDeathTest,
           SetIsLoadBalancerPeerRejectsNonLoadBalancerPortConnections,
           "Client claimed to be from a loadBalancer, but is not on load balancer port") {
    TestFixture tf;
    Notification<test::SessionThread*> sessionCreated;
    tf.sessionManager().setOnStartSession(
        [&](test::SessionThread& st) { sessionCreated.set(&st); });

    ConnectionThread connectThread(tf.tla().listenerMainPort(), &setNoLinger);

    auto& st = *sessionCreated.get();
    st.session()->setIsLoadBalancerPeer(true);
}

}  // namespace
}  // namespace mongo::transport
