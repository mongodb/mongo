// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/transport/handoff/handoff_session.h"

#include "mongo/base/data_range.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/auth/restriction_environment.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/rpc/message.h"
#include "mongo/transport/handoff/handoff_s2n_init.h"
#include "mongo/transport/handoff/handoff_test_util.h"
#include "mongo/transport/handoff/session_handoff_message_gen.h"
#include "mongo/transport/proxy_protocol_header_parser.h"
#include "mongo/transport/proxy_protocol_test_util.h"
#include "mongo/transport/session_manager_common_mock.h"
#include "mongo/transport/transport_layer_mock.h"
#include "mongo/transport/transport_options.h"
#include "mongo/transport/transport_options_gen.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"
#include "mongo/util/errno_util.h"
#include "mongo/util/future.h"
#include "mongo/util/net/hostandport.h"
#include "mongo/util/net/ssl_manager.h"
#include "mongo/util/net/ssl_peer_info.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/shared_buffer.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <s2n.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <boost/optional/optional.hpp>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>

namespace mongo::transport {
namespace {

enum class HandoffOutcome { Succeeded, Failed };

/**
 * Returns the value of the "handoff" counter for `outcome`. Asserts that the
 * metric is present.
 */
long long getHandoffServerStatusMetric(HandoffOutcome outcome) {
    BSONObjBuilder bob;
    globalMetricTreeSet()[ClusterRole::None].appendTo(bob);
    const BSONObj root = bob.obj();
    const char* leaf = outcome == HandoffOutcome::Succeeded ? "succeeded" : "failed";
    BSONElement elem = root["metrics"]["network"]["handoff"][leaf];
    ASSERT_FALSE(elem.eoo());
    return elem.isNumber() ? elem.numberLong() : 0;
}

/**
 * Reads an entire buffer from an fd, retrying short reads.
 */
void readAll(int fd, char* buf, size_t len) {
    size_t totalRead = 0;
    while (totalRead < len) {
        ssize_t n = ::recv(fd, buf + totalRead, len - totalRead, 0);
        ASSERT_GT(n, 0) << "recv failed or closed: " << errorMessage(lastSocketError());
        totalRead += n;
    }
}

/**
 * Waits until the specified file descriptor is _not_ ready for reading.
 * Checks for readability at most once per specified retry interval.
 * This function triggers a test failure if any of the following occurs:
 * - system error
 * - the specified timeout elapses
 * - the write end of the file descriptor shuts down
 */
void waitUntilDataConsumed(
    int fd,
    std::chrono::steady_clock::duration timeout,
    std::chrono::steady_clock::duration checkInterval = std::chrono::milliseconds(1)) {
    ::pollfd interests;
    interests.fd = fd;
    interests.events = POLLIN;
    const int timeoutMs = 0;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        const int rc = ::poll(&interests, 1, timeoutMs);
        if (rc == -1) {
            const int error = errno;
            ASSERT_EQ(error, EINTR);
            continue;
        }
        if (rc == 0) {
            // `fd` is not readable
            break;
        }
        invariant(rc == 1);
        ASSERT_FALSE(interests.revents & POLLHUP);
        ASSERT_FALSE(interests.revents & POLLERR);
        ASSERT_TRUE(interests.revents & POLLIN);
        ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "timed out";
        std::this_thread::sleep_for(checkInterval);
    }
};

std::tuple<char, std::error_code> readTaskStateFromProcfsStat(
    const std::filesystem::path& taskProcfsStatPath) {
    int rc;
    do {
        rc = ::open(taskProcfsStatPath.c_str(), O_RDONLY);
    } while (rc == -1 && errno == EINTR);
    if (rc == -1) {
        return {'\0', std::error_code(errno, std::system_category())};
    }
    const int fd = rc;
    ScopeGuard closer{[&]() {
        (void)::close(fd);
    }};

    char buffer[256];
    ssize_t size;
    do {
        size = ::read(fd, buffer, sizeof buffer);
    } while (size == -1 && errno == EINTR);
    if (size == -1) {
        return {'\0', std::error_code(errno, std::system_category())};
    }
    if (size == 0) {
        return {'\0', std::make_error_code(std::errc::no_such_process)};
    }
    const std::string_view prefix{buffer, size_t(size)};
    // We're looking for the one-char <state> in "<pid> (<command_name>) <state> <other_fields...>"
    const char state = prefix[prefix.rfind(')') + 2];
    return {state, std::error_code()};
}

std::filesystem::path thisTaskProcfsStatPath() {
    return std::filesystem::canonical("/proc/thread-self/stat");
}

void waitUntilTaskIsAsleep(const std::filesystem::path& taskProcfsStatPath,
                           std::chrono::steady_clock::duration timeout,
                           std::chrono::steady_clock::duration checkInterval) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        const auto [state, error] = readTaskStateFromProcfsStat(taskProcfsStatPath);
        ASSERT_FALSE(error) << error;
        if (state == 'S') {
            break;  // sleeping
        }
        ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "Most recent state: " << state;
        std::this_thread::sleep_for(checkInterval);
    }
}

/**
 * ThreadSleepOneTimeNotification is a synchronization mechanism that allows one thread to wait
 * until another thread has indicated that it is about to go to sleep and then goes to sleep.
 *
 * ThreadSleepOneTimeNotification is used to test behavior like "when the session thread is blocked
 * in waitForData(), a call to end() from another thread wakes up the session thread."
 *
 * The thread that is about to go to sleep calls notifyAboutToSleep to indicate that it is about to
 * go to sleep. Subsequent calls to notifyAboutToSleep have no effect.
 *
 * The thread that is interested in waiting for the other thread to go to sleep calls
 * waitForEnterSleep. If the specified timeout elapses, then a test failure is triggered.
 * Otherwise, waitForEnterSleep returns when the other thread has both indicated that it is going to
 * sleep and then is actually asleep.
 * waitForEnterSleep checks the state of the other thread at an optionally specified interval.
 */
class ThreadSleepOneTimeNotification {
public:
    void notifyAboutToSleep();
    void waitForEnterSleep(std::chrono::milliseconds timeout,
                           std::chrono::milliseconds checkInterval = std::chrono::milliseconds(1));

private:
    PromiseAndFuture<std::filesystem::path> taskStat = makePromiseFuture<std::filesystem::path>();
    bool taskStatPublished = false;
};

void ThreadSleepOneTimeNotification::notifyAboutToSleep() {
    if (!std::exchange(taskStatPublished, true)) {
        taskStat.promise.emplaceValue(thisTaskProcfsStatPath());
    }
}

void ThreadSleepOneTimeNotification::waitForEnterSleep(std::chrono::milliseconds timeout,
                                                       std::chrono::milliseconds checkInterval) {
    waitUntilTaskIsAsleep(std::move(taskStat.future).get(), timeout, checkInterval);
}

/**
 * Base fixture for tests that operate in Cleartext mode. setUp creates a unix domain socketpair.
 * Tests call makeSession() to construct a HandoffSession on one end and drive the other
 * end via proxyFd(). The null TransportLayer and null s2n_config suffice because no TLS
 * deserialization is needed.
 */
class HandoffSessionCleartextFixture : public unittest::Test {
protected:
    void setUp() override {
        int fds[2];
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0)
            << "socketpair failed: " << errorMessage(lastSocketError());
        _mongodFd = fds[0];
        _proxyFd = fds[1];
    }

    void tearDown() override {
        closeProxy();
    }

    enum class SessionType {
        Standard,
        LoadBalanced,
        Priority,
    };

    std::shared_ptr<HandoffSession> makeSession(SessionType sessionType = SessionType::Standard) {
        return std::make_shared<HandoffSession>(HandoffSession::Params{
            .fd = _mongodFd,
            .localAddress = std::filesystem::path("/dummy/mongod"),
            .transportLayer = nullptr,
            .acceptedOnLoadBalancedSocket = sessionType == SessionType::LoadBalanced,
            .acceptedOnPrioritySocket = sessionType == SessionType::Priority,
            .s2nConfig = nullptr,
            .posix = _posix});
    }

    int mongodFd() const {
        return _mongodFd;
    }

    int proxyFd() const {
        return _proxyFd;
    }

    void closeProxy() {
        if (_proxyFd >= 0) {
            ::close(_proxyFd);
            _proxyFd = -1;
        }
    }

    MockPOSIXInterface& posix() {
        return _posix;
    }

private:
    int _mongodFd = -1;
    int _proxyFd = -1;
    MockPOSIXInterface _posix;
};

//
// Properties: static session interface properties that hold regardless of mode or operation.
//

class HandoffSessionPropertiesTest : public HandoffSessionCleartextFixture {};

/** A freshly constructed session begins in Cleartext mode. */
TEST_F(HandoffSessionPropertiesTest, InitialStateIsCleartext) {
    auto session = makeSession();
    ASSERT_EQ(session->getState_forTest(), HandoffSession::State::Cleartext);
}

/** A freshly constructed session is connected. */
TEST_F(HandoffSessionPropertiesTest, InitialStateIsConnected) {
    auto session = makeSession();
    ASSERT_TRUE(session->isConnected());
}

/**
 * A handoff session can be configured to be load balanced, priority, both, or neither.
 * The cases we expect to encounter are load balanced, priority, and neither (standard).
 */
TEST_F(HandoffSessionPropertiesTest, SessionType) {
    {
        auto session = makeSession(SessionType::Standard);
        ASSERT_FALSE(session->isConnectedToLoadBalancerPort());
    }
    {
        auto session = makeSession(SessionType::LoadBalanced);
        ASSERT_TRUE(session->isConnectedToLoadBalancerPort());
        ASSERT_FALSE(session->isConnectedToPriorityPort());
    }
    {
        auto session = makeSession(SessionType::Priority);
        ASSERT_FALSE(session->isConnectedToLoadBalancerPort());
        ASSERT_TRUE(session->isConnectedToPriorityPort());
    }
}

/**
 * A handoff session is always reports that it is connected via a proxy unix socket.
 *
 * Strictly speaking, after handoff the session is _not_ connected to a proxy unix domain socket (or
 * at least that's very unlikely). This predicate, though, is interpreted as "the session was
 * created in response to a connection that was accepted on a unix domain socket for use by the
 * secure frontend process," and in that sense it is always true, even after handoff.
 */
TEST_F(HandoffSessionPropertiesTest, IsConnectedToProxyUnixSocket) {
    auto session = makeSession();
    ASSERT_TRUE(session->isConnectedToProxyUnixSocket());
}

/** A handoff session is never exempted by a CIDR list. */
TEST_F(HandoffSessionPropertiesTest, NotExemptedByCIDRList) {
    auto session = makeSession();
    ASSERT_FALSE(session->isExemptedByCIDRList({}));
}

/**
 * isConnected() returns false when the peer half-closes its write direction via shutdown(SHUT_WR).
 * shutdown(SHUT_WR) sets POLLIN|POLLRDHUP in revents but not POLLHUP (which only appears once both
 * directions are closed). Without POLLRDHUP in the events mask and revents check, isConnected()
 * would incorrectly return true.
 */
TEST_F(HandoffSessionPropertiesTest, IsConnectedReturnsFalseOnPeerShutdownWrite) {
    auto session = makeSession();
    ::shutdown(proxyFd(), SHUT_WR);
    ASSERT_FALSE(session->isConnected());
}

class HandoffSessionPropertiesDeathTest : public HandoffSessionCleartextFixture {};

/** cancelAsyncOperations() is a no-op and does not crash. */
TEST_F(HandoffSessionPropertiesTest, CancelAsyncOperationsIsNoOp) {
    auto session = makeSession();
    session->cancelAsyncOperations();
}

DEATH_TEST_F(HandoffSessionPropertiesDeathTest,
             AsyncSourceMessageIsUnsupported,
             "Hit a MONGO_UNREACHABLE") {
    (void)makeSession()->asyncSourceMessage();
}

DEATH_TEST_F(HandoffSessionPropertiesDeathTest,
             AsyncSinkMessageIsUnsupported,
             "Hit a MONGO_UNREACHABLE") {
    (void)makeSession()->asyncSinkMessage(makeMessage(dbMsg, BSON("a" << 1)));
}

DEATH_TEST_F(HandoffSessionPropertiesDeathTest,
             AsyncWaitForDataIsUnsupported,
             "Hit a MONGO_UNREACHABLE") {
    (void)makeSession()->asyncWaitForData();
}

DEATH_TEST_F(HandoffSessionPropertiesDeathTest,
             ValidateProxyUnixSocketPeerPermissionsIsUnsupported,
             "Hit a MONGO_UNREACHABLE") {
    (void)makeSession()->validateProxyUnixSocketPeerPermissions();
}

DEATH_TEST_F(HandoffSessionPropertiesDeathTest,
             SetTimeoutIsUnsupported,
             "Hit a MONGO_UNREACHABLE") {
    makeSession()->setTimeout(Milliseconds{100});
}

class HandoffSessionLoadBalancerTest : public ServiceContextTest {
public:
    void setUp() override {
        ServiceContextTest::setUp();
        int fds[2];
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0)
            << "socketpair failed: " << errorMessage(lastSocketError());
        _mongodFd = fds[0];
        _proxyFd = fds[1];

        auto sm = std::make_unique<MockSessionManagerCommon>(getServiceContext());
        _sessionManager = sm.get();
        _tl = std::make_unique<TransportLayerMock>(std::move(sm));
    }

    void tearDown() override {
        if (_proxyFd >= 0) {
            ::close(_proxyFd);
            _proxyFd = -1;
        }
        ServiceContextTest::tearDown();
    }

    std::shared_ptr<HandoffSession> makeLoadBalancedSession() {
        return std::make_shared<HandoffSession>(
            HandoffSession::Params{.fd = _mongodFd,
                                   .localAddress = std::filesystem::path("/dummy/mongod"),
                                   .transportLayer = _tl.get(),
                                   .acceptedOnLoadBalancedSocket = true,
                                   .acceptedOnPrioritySocket = false,
                                   .s2nConfig = nullptr,
                                   .posix = _posix});
    }

    MockSessionManagerCommon& sessionManager() {
        return *_sessionManager;
    }

    MockPOSIXInterface& posix() {
        return _posix;
    }

private:
    int _mongodFd = -1;
    int _proxyFd = -1;
    MockPOSIXInterface _posix;
    MockSessionManagerCommon* _sessionManager = nullptr;
    std::unique_ptr<TransportLayerMock> _tl;
};

/**
 * setIsLoadBalancerPeer tracks whether the session is a load balancer peer, and increments and
 * decrements the number of load balancer sessions in the session manager accordingly.
 */
TEST_F(HandoffSessionLoadBalancerTest, SetIsLoadBalancerPeerBasic) {
    auto session = makeLoadBalancedSession();

    ASSERT_FALSE(session->isLoadBalancerPeer());
    ASSERT_FALSE(session->bindsToOperationState());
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

TEST_F(HandoffSessionLoadBalancerTest, SetIsLoadBalancerPeerIsIdempotent) {
    auto session = makeLoadBalancedSession();

    session->setIsLoadBalancerPeer(true);
    session->setIsLoadBalancerPeer(true);
    ASSERT_EQ(sessionManager().getSessionStats().numLoadBalancedSessions, 1);

    session->setIsLoadBalancerPeer(false);
    session->setIsLoadBalancerPeer(false);
    ASSERT_EQ(sessionManager().getSessionStats().numLoadBalancedSessions, 0);
}

/**
 * setIsLoadBalancerPeer rejects a connection claiming to be from a load balancer when the session
 * was not accepted on the load balancer port.
 */
DEATH_TEST_F(HandoffSessionPropertiesDeathTest,
             SetIsLoadBalancerPeerRejectsNonLoadBalancerPortConnections,
             "Client claimed to be from a loadBalancer, but is not on load balancer port") {
    makeSession()->setIsLoadBalancerPeer(true);
}

//
// Pre-handoff: message behavior in Cleartext mode.
//

class HandoffSessionPreHandoffMessageTest : public HandoffSessionCleartextFixture {};

/**
 * appendToBSON includes the session id, Cleartext state, and remote/local addresses from the
 * constructor.
 */
TEST_F(HandoffSessionPreHandoffMessageTest, AppendToBSONIncludesSessionInfo) {
    auto session = makeSession();

    BSONObjBuilder bb;
    session->appendToBSON(bb);
    auto obj = bb.obj();
    ASSERT_TRUE(obj.hasField("id"));
    ASSERT_EQ(obj.getStringField("state"), "cleartext");
    ASSERT_EQ(obj.getStringField("remote"), "anonymous unix socket");
    ASSERT_EQ(obj.getStringField("local"), "/dummy/mongod");
}

/** sourceMessage() returns the message. */
TEST_F(HandoffSessionPreHandoffMessageTest, SourceMessageReturnsMessage) {
    auto session = makeSession();

    Message msg = makeMessage(dbMsg, BSON("hello" << 1));
    writeAll(proxyFd(), msg.buf(), msg.size());

    auto result = session->sourceMessage();
    ASSERT_OK(result.getStatus());
    ASSERT_EQ(result.getValue().size(), msg.size());
    ASSERT_EQ(memcmp(result.getValue().buf(), msg.buf(), msg.size()), 0);
}

/** Several messages sent back-to-back are sourced in order. */
TEST_F(HandoffSessionPreHandoffMessageTest, SourceMessagePreservesOrder) {
    auto session = makeSession();

    std::vector<Message> sent;
    for (int i = 0; i < 3; ++i) {
        sent.push_back(makeMessage(dbMsg, BSON("n" << i)));
    }
    for (const auto& m : sent) {
        writeAll(proxyFd(), m.buf(), m.size());
    }

    for (const auto& m : sent) {
        auto result = session->sourceMessage();
        ASSERT_OK(result.getStatus());
        ASSERT_EQ(result.getValue().size(), m.size());
        ASSERT_EQ(memcmp(result.getValue().buf(), m.buf(), m.size()), 0);
    }
}

/** sourceMessage() succeeds on a message with no body beyond the header. */
TEST_F(HandoffSessionPreHandoffMessageTest, SourceMessageWithNoBody) {
    auto session = makeSession();

    MSGHEADER::Value header;
    MsgData::View view(reinterpret_cast<char*>(&header));
    view.setLen(sizeof(MSGHEADER::Value));
    view.setId(nextMessageId());
    view.setResponseToMsgId(0);
    view.setOperation(dbMsg);

    writeAll(proxyFd(), reinterpret_cast<const char*>(&header), sizeof(header));

    auto result = session->sourceMessage();
    ASSERT_OK(result.getStatus());
    ASSERT_EQ(result.getValue().size(), static_cast<int>(sizeof(MSGHEADER::Value)));
    ASSERT_EQ(memcmp(result.getValue().buf(), &header, sizeof(MSGHEADER::Value)), 0);
}

/** sourceMessage() reassembles a message delivered in small chunks. */
TEST_F(HandoffSessionPreHandoffMessageTest, SourceMessageReassemblesFragmentedMessage) {
    auto session = makeSession();

    Message msg = makeMessage(dbMsg, BSON("payload" << std::string(64, 'x')));
    const int totalSize = msg.size();

    // Write the message out in tiny chunks from a separate thread. Both the header and body
    // arrive across multiple reads.
    std::thread sender([&] {
        const char* p = msg.buf();
        size_t off = 0;
        constexpr size_t kChunk = 7;
        while (off < static_cast<size_t>(totalSize)) {
            size_t n = std::min(kChunk, static_cast<size_t>(totalSize) - off);
            const int flags = 0;
            ssize_t sent;
            do {
                sent = ::send(proxyFd(), p + off, n, flags);
            } while (sent == -1 && errno == EINTR);
            ASSERT_GT(sent, 0) << "send failed: " << errorMessage(lastSocketError());
            off += sent;
            // Wait for the session thread (the test driver thread) to consume the data.
            waitUntilDataConsumed(mongodFd(), std::chrono::seconds(1));
        }
    });

    auto result = session->sourceMessage();
    sender.join();

    ASSERT_OK(result.getStatus());
    ASSERT_EQ(result.getValue().size(), totalSize);
    ASSERT_EQ(memcmp(result.getValue().buf(), msg.buf(), totalSize), 0);
}

/** sinkMessage() delivers a message to the peer. */
TEST_F(HandoffSessionPreHandoffMessageTest, SinkMessageDeliversMessage) {
    auto session = makeSession();

    Message msg = makeMessage(dbMsg, BSON("reply" << 1));
    int msgSize = msg.size();
    std::vector<char> original(msg.buf(), msg.buf() + msgSize);
    ASSERT_OK(session->sinkMessage(std::move(msg)));

    auto buf = SharedBuffer::allocate(msgSize);
    readAll(proxyFd(), buf.get(), msgSize);

    ASSERT_EQ(memcmp(buf.get(), original.data(), msgSize), 0);
}

/** sourceMessage() rejects a header whose length is below the minimum. */
TEST_F(HandoffSessionPreHandoffMessageTest, SourceMessageRejectsTooSmallLength) {
    auto session = makeSession();

    MSGHEADER::Value header;
    MsgData::View view(reinterpret_cast<char*>(&header));
    view.setLen(static_cast<int32_t>(sizeof(MSGHEADER::Value)) - 1);
    view.setId(nextMessageId());
    view.setResponseToMsgId(0);
    view.setOperation(dbMsg);

    writeAll(proxyFd(), reinterpret_cast<const char*>(&header), sizeof(header));

    auto result = session->sourceMessage();
    ASSERT_EQ(result.getStatus().code(), ErrorCodes::ProtocolError);
}

/**
 * A pre-auth handoff session must reject a message whose declared length exceeds the pre-auth
 * limit (gPreAuthMaximumMessageSizeBytes), even though that length is still below the post-auth
 * MaxMessageSizeBytes.
 */
TEST_F(HandoffSessionPreHandoffMessageTest, PreAuthSourceMessageRejectsMessageAbovePreAuthLimit) {
    auto session = makeSession();
    session->setPreauthIngress(true);

    MSGHEADER::Value header;
    MsgData::View view(reinterpret_cast<char*>(&header));
    view.setLen(gPreAuthMaximumMessageSizeBytes.loadRelaxed() + 1);
    view.setId(nextMessageId());
    view.setResponseToMsgId(0);
    view.setOperation(dbMsg);

    writeAll(proxyFd(), reinterpret_cast<const char*>(&header), sizeof(header));

    auto result = session->sourceMessage();
    ASSERT_EQ(result.getStatus().code(), ErrorCodes::ProtocolError);
}

/**
 * A post-auth handoff session must reject a message whose declared length exceeds
 * MaxMessageSizeBytes.
 */
TEST_F(HandoffSessionPreHandoffMessageTest, PostAuthSourceMessageRejectsMessageAbovePostAuthLimit) {
    auto session = makeSession();

    MSGHEADER::Value header;
    MsgData::View view(reinterpret_cast<char*>(&header));
    view.setLen(static_cast<int32_t>(MaxMessageSizeBytes) + 1);
    view.setId(nextMessageId());
    view.setResponseToMsgId(0);
    view.setOperation(dbMsg);

    writeAll(proxyFd(), reinterpret_cast<const char*>(&header), sizeof(header));

    auto result = session->sourceMessage();
    ASSERT_EQ(result.getStatus().code(), ErrorCodes::ProtocolError);
}

/**
 * A post-auth handoff session must accept a message whose declared length exceeds the pre-auth
 * limit (gPreAuthMaximumMessageSizeBytes) but is still below MaxMessageSizeBytes.
 */
TEST_F(HandoffSessionPreHandoffMessageTest, PostAuthSourceMessageAcceptsMessageAbovePreAuthLimit) {
    auto session = makeSession();

    const int32_t preAuthLimit = gPreAuthMaximumMessageSizeBytes.loadRelaxed();
    Message msg = makeMessage(dbMsg, BSON("payload" << std::string(preAuthLimit + 1024, 'x')));
    ASSERT_GT(msg.size(), preAuthLimit);
    ASSERT_LT(msg.size(), static_cast<int>(MaxMessageSizeBytes));
    writeAll(proxyFd(), msg.buf(), msg.size());

    auto result = session->sourceMessage();
    ASSERT_OK(result.getStatus());
    ASSERT_EQ(result.getValue().size(), msg.size());
    ASSERT_EQ(memcmp(result.getValue().buf(), msg.buf(), msg.size()), 0);
}

/**
 * A non-handoff message that arrives with an SCM_RIGHTS fd is returned normally. The stray fd is
 * closed rather than leaked. Closure is verified via a pipe. When the write end is fully closed,
 * a non-blocking read of the read end returns EOF.
 */
TEST_F(HandoffSessionPreHandoffMessageTest, NonHandoffMessageWithFdIsClosed) {
    auto session = makeSession();

    int pipeFds[2];
    ASSERT_EQ(::pipe(pipeFds), 0) << "pipe failed: " << errorMessage(lastSocketError());
    int pipeRead = pipeFds[0];
    int pipeWrite = pipeFds[1];
    ON_BLOCK_EXIT([&] { ::close(pipeRead); });

    Message msg = makeMessage(dbMsg, BSON("ping" << 1));
    sendMessageWithFds(proxyFd(), msg, {pipeWrite});
    // The message is already in the kernel socket buffer, so closing our copy of the pipe
    // write end does not affect message delivery. Once the session also closes its copy, no
    // open file descriptions for the write end remain and the read end returns EOF.
    ::close(pipeWrite);

    auto result = session->sourceMessage();
    ASSERT_OK(result.getStatus());
    ASSERT_EQ(result.getValue().size(), msg.size());
    ASSERT_EQ(memcmp(result.getValue().buf(), msg.buf(), msg.size()), 0);

    // Verify that the session closed the stray fd by checking for EOF on the pipe read end.
    int flags = ::fcntl(pipeRead, F_GETFL, 0);
    ASSERT_EQ(::fcntl(pipeRead, F_SETFL, flags | O_NONBLOCK), 0);
    char buf;
    ssize_t n = ::read(pipeRead, &buf, 1);
    ASSERT_EQ(n, 0) << "received fd was leaked: pipe write end still open (read returned " << n
                    << ", errno " << errno << ")";
}

/** sourceMessage() fails when the peer closes the connection. */
TEST_F(HandoffSessionPreHandoffMessageTest, SourceMessageFailsOnPeerDisconnect) {
    auto session = makeSession();
    closeProxy();

    ASSERT_EQ(session->sourceMessage().getStatus().code(), ErrorCodes::SocketException);
    ASSERT_FALSE(session->isConnected());
}

/** sinkMessage() fails when the peer closes the connection. */
TEST_F(HandoffSessionPreHandoffMessageTest, SinkMessageFailsOnPeerDisconnect) {
    auto session = makeSession();
    closeProxy();

    ASSERT_EQ(session->sinkMessage(makeMessage(dbMsg, BSON("ping" << 1))).code(),
              ErrorCodes::SocketException);
    ASSERT_FALSE(session->isConnected());
}

//
// Pre-handoff: session termination in Cleartext mode.
//

class HandoffSessionPreHandoffEndSessionTest : public HandoffSessionCleartextFixture {};

/** end() disconnects the session and closes the proxy UDS fd. */
TEST_F(HandoffSessionPreHandoffEndSessionTest, EndDisconnectsSessionAndClosesProxyUdsFd) {
    auto session = makeSession();
    session->end();
    ASSERT_FALSE(session->isConnected());

    // Verify that the session closed the UDS fd by checking for EOF on proxyFd().
    char buf;
    ASSERT_EQ(::recv(proxyFd(), &buf, 1, 0), 0);
}

/** end() is idempotent. */
TEST_F(HandoffSessionPreHandoffEndSessionTest, EndIsIdempotent) {
    auto session = makeSession();
    session->end();
    session->end();
    ASSERT_FALSE(session->isConnected());
}

/** sourceMessage() after end() fails. */
TEST_F(HandoffSessionPreHandoffEndSessionTest, SourceMessageAfterEndFails) {
    auto session = makeSession();
    session->end();

    auto result = session->sourceMessage();
    ASSERT_EQ(result.getStatus().code(), ErrorCodes::SocketException);
}

/** sinkMessage() after end() fails. */
TEST_F(HandoffSessionPreHandoffEndSessionTest, SinkMessageAfterEndFails) {
    auto session = makeSession();
    session->end();

    auto status = session->sinkMessage(makeMessage(dbMsg, BSON("a" << 1)));
    ASSERT_EQ(status.code(), ErrorCodes::SocketException);
}

/** waitForData() after end() succeeds immediately instead of blocking. */
TEST_F(HandoffSessionPreHandoffEndSessionTest, WaitForDataAfterEndSucceeds) {
    auto session = makeSession();
    session->end();
    ASSERT_OK(session->waitForData());
}

/**
 * waitForData() returns OK after shutdown(SHUT_WR) with no data — the EOF is readable.
 * The subsequent sourceMessage() fails because there is no data.
 */
TEST_F(HandoffSessionPreHandoffEndSessionTest,
       WaitForDataSucceedsAfterPeerShutdownWriteWithNoData) {
    auto session = makeSession();
    ::shutdown(proxyFd(), SHUT_WR);
    ASSERT_OK(session->waitForData());
    ASSERT_EQ(session->sourceMessage().getStatus().code(), ErrorCodes::SocketException);
}

/**
 * waitForData() returns OK after shutdown(SHUT_WR) with data — the data is readable.
 * The subsequent sourceMessage() succeeds.
 */
TEST_F(HandoffSessionPreHandoffEndSessionTest, WaitForDataSucceedsAfterPeerShutdownWriteWithData) {
    auto session = makeSession();
    Message msg = makeMessage(dbMsg, BSON("ping" << 1));
    writeAll(proxyFd(), msg.buf(), msg.size());
    ::shutdown(proxyFd(), SHUT_WR);
    ASSERT_OK(session->waitForData());
    ASSERT_OK(session->sourceMessage());
}

/**
 * waitForData() returns OK after close() with no data — the EOF is readable.
 * The subsequent sourceMessage() fails because there is no data.
 */
TEST_F(HandoffSessionPreHandoffEndSessionTest, WaitForDataSucceedsAfterPeerCloseWithNoData) {
    auto session = makeSession();
    closeProxy();
    ASSERT_OK(session->waitForData());
    ASSERT_EQ(session->sourceMessage().getStatus().code(), ErrorCodes::SocketException);
}

/**
 * waitForData() returns OK after close() with data — the data is readable.
 * The subsequent sourceMessage() succeeds.
 */
TEST_F(HandoffSessionPreHandoffEndSessionTest, WaitForDataSucceedsAfterPeerCloseWithData) {
    auto session = makeSession();
    Message msg = makeMessage(dbMsg, BSON("ping" << 1));
    writeAll(proxyFd(), msg.buf(), msg.size());
    closeProxy();
    ASSERT_OK(session->waitForData());
    ASSERT_OK(session->sourceMessage());
}

/**
 * end() called concurrently with a blocked waitForData() must wake the blocked poll()
 * immediately. Without ::shutdown(SHUT_RDWR) before ::close(), Linux does not unblock a
 * concurrent poll() on close() alone.
 */
TEST_F(HandoffSessionPreHandoffEndSessionTest, EndUnblocksBlockedWaitForData) {
    ThreadSleepOneTimeNotification sync;

    posix().onPoll = [&](::pollfd fds[], nfds_t nfds, int timeoutMillis) {
        sync.notifyAboutToSleep();
        return ::poll(fds, nfds, timeoutMillis);
    };

    auto session = makeSession();
    auto fut = std::async(std::launch::async, [&] { return session->waitForData(); });

    // Wait until waitForData() enters poll(), then verify that end() wakes it up.
    sync.waitForEnterSleep(std::chrono::seconds(1));
    session->end();
    ASSERT_EQ(fut.wait_for(std::chrono::seconds(5)), std::future_status::ready)
        << "end() failed to unblock waitForData()";
    ASSERT_OK(fut.get());
}

//
// OP_HANDOFF message validation: error paths that fail before any s2n config is used. A null
// config suffices.
//

class HandoffSessionHandoffMessageValidationTest : public HandoffSessionCleartextFixture {
protected:
    /**
     * This helper sends an OP_HANDOFF message with a throwaway fd attached and closes the
     * test's copy of that fd. The session takes ownership of the received fd and closes it
     * on the expected failure path.
     */
    StatusWith<Message> sourceHandoffWithFd(const std::shared_ptr<HandoffSession>& session,
                                            const Message& msg) {
        int fdToSend = ::open("/dev/null", O_RDONLY);
        ASSERT_GTE(fdToSend, 0) << "open /dev/null failed: " << errorMessage(lastSocketError());
        sendMessageWithFds(proxyFd(), msg, {fdToSend});
        ::close(fdToSend);
        return session->sourceMessage();
    }
};

/** OP_HANDOFF without an accompanying SCM_RIGHTS fd is rejected. */
TEST_F(HandoffSessionHandoffMessageValidationTest, SourceMessageRejectsHandoffWithoutFd) {
    auto session = makeSession();

    const std::vector<uint8_t> serializedState(16, 0);
    const std::vector<uint8_t> extraCleartext;
    Message msg = buildSessionHandoffMessage(serializedState, extraCleartext);
    writeAll(proxyFd(), msg.buf(), msg.size());  // Sent without an attached fd.

    ASSERT_EQ(session->sourceMessage().getStatus().code(), ErrorCodes::ProtocolError);
}

/** OP_HANDOFF with an empty (header-only) body is rejected. */
TEST_F(HandoffSessionHandoffMessageValidationTest, SourceMessageRejectsHandoffWithEmptyBody) {
    auto session = makeSession();

    MSGHEADER::Value header;
    MsgData::View view(reinterpret_cast<char*>(&header));
    view.setLen(sizeof(MSGHEADER::Value));
    view.setId(nextMessageId());
    view.setResponseToMsgId(0);
    view.setOperation(dbSessionHandoff);

    auto buf = SharedBuffer::allocate(sizeof(MSGHEADER::Value));
    memcpy(buf.get(), &header, sizeof(MSGHEADER::Value));
    Message msg(std::move(buf));

    ASSERT_EQ(sourceHandoffWithFd(session, msg).getStatus().code(), ErrorCodes::ProtocolError);
}

/** OP_HANDOFF with an undersized BSON body is rejected. */
TEST_F(HandoffSessionHandoffMessageValidationTest, SourceMessageRejectsHandoffUndersizedBSONBody) {
    auto session = makeSession();

    // The minimum BSON object size is 5, so if we send an OP_HANDOFF message with a body of size 4,
    // it will fail to validate.
    const int totalLen = sizeof(MSGHEADER::Value) + 4;
    auto buf = SharedBuffer::allocate(totalLen);
    MsgData::View view(buf.get());
    view.setLen(totalLen);
    view.setId(nextMessageId());
    view.setResponseToMsgId(0);
    view.setOperation(dbSessionHandoff);
    const char justTheInt32SizePrefixSayingSize4[] = {'\x04', '\0', '\0', '\0'};
    std::ranges::copy(justTheInt32SizePrefixSayingSize4, view.data());
    Message msg(std::move(buf));

    ASSERT_EQ(sourceHandoffWithFd(session, msg).getStatus().code(), ErrorCodes::ProtocolError);
}

/**
 * OP_HANDOFF with a BSON length prefix larger than the message body is rejected cleanly, without
 * reading past the buffer. This guards against heap over-reads and is meaningful under ASAN.
 */
TEST_F(HandoffSessionHandoffMessageValidationTest,
       SourceMessageRejectsHandoffWithMalformedBsonBody) {
    auto session = makeSession();

    constexpr int kBodyLen = 16;
    int totalLen = sizeof(MSGHEADER::Value) + kBodyLen;
    auto buf = SharedBuffer::allocate(totalLen);
    MsgData::View view(buf.get());
    view.setLen(totalLen);
    view.setId(nextMessageId());
    view.setResponseToMsgId(0);
    view.setOperation(dbSessionHandoff);

    // Write a BSON length prefix far larger than the actual body. The remaining bytes are
    // non-EOO filler that an unguarded BSONObj would iterate past the allocation boundary.
    int32_t oversizedBsonLength = kBodyLen + 4096;
    DataView(view.data()).write<LittleEndian<int32_t>>(oversizedBsonLength);
    memset(view.data() + sizeof(oversizedBsonLength), 0x10, kBodyLen - sizeof(oversizedBsonLength));
    Message msg(std::move(buf));

    ASSERT_EQ(sourceHandoffWithFd(session, msg).getStatus().code(), ErrorCodes::ProtocolError);
}

/** OP_HANDOFF with a valid BSON body that lacks the s2nState field is rejected. */
TEST_F(HandoffSessionHandoffMessageValidationTest, SourceMessageRejectsHandoffWithMissingS2NState) {
    auto session = makeSession();

    Message msg = makeMessage(dbSessionHandoff, BSONObj());
    ASSERT_EQ(sourceHandoffWithFd(session, msg).getStatus().code(), ErrorCodes::IDLFailedToParse);
}

/**
 * OP_HANDOFF with two fds packed into a single SCM_RIGHTS cmsghdr is rejected with ProtocolError.
 * Both fds fit in CMSG_SPACE(sizeof(int)) without MSG_CTRUNC, so the session must close them
 * explicitly: the extra fd in the SCM_RIGHTS loop and the first fd on rejection.
 */
TEST_F(HandoffSessionHandoffMessageValidationTest, SourceMessageRejectsHandoffWithMultipleFds) {
    auto session = makeSession();

    int pipeFds[2];
    ASSERT_EQ(::pipe(pipeFds), 0) << "pipe failed: " << errorMessage(lastSocketError());
    int pipeRead = pipeFds[0];
    int pipeWrite = pipeFds[1];
    ON_BLOCK_EXIT([&] { ::close(pipeRead); });

    // Duplicate the write end so we can send two distinct fds in the same SCM_RIGHTS cmsghdr.
    int pipeWriteDup = ::dup(pipeWrite);
    ASSERT_GTE(pipeWriteDup, 0) << "dup failed: " << errorMessage(lastSocketError());

    const std::vector<uint8_t> serializedState(16, 0);
    const std::vector<uint8_t> extraCleartext;
    Message msg = buildSessionHandoffMessage(serializedState, extraCleartext);
    sendMessageWithFds(proxyFd(), msg, {pipeWrite, pipeWriteDup});
    // Close our copies now that they are queued. The session holds the only remaining
    // write-end references once it receives them.
    ::close(pipeWrite);
    ::close(pipeWriteDup);

    ASSERT_EQ(session->sourceMessage().getStatus().code(), ErrorCodes::ProtocolError);

    // Verify that the session closed both received fds by checking for EOF on the pipe read end.
    // Both fds fit in CMSG_SPACE(sizeof(int)) without MSG_CTRUNC, so the session must
    // close them explicitly rather than relying on the kernel.
    int flags = ::fcntl(pipeRead, F_GETFL, 0);
    ASSERT_EQ(::fcntl(pipeRead, F_SETFL, flags | O_NONBLOCK), 0);
    char buf;
    ssize_t n = ::read(pipeRead, &buf, 1);
    ASSERT_EQ(n, 0) << "received fds were leaked";
}

bool isIpv6Address(const std::string& addr) {
    // Every IPv6 text form contains a colon, and no IPv4 text form does.
    return addr.find(':') != std::string::npos;
}

/**
 * Base fixture for tests that require a real TLS handshake. HandoffTlsState runs the handshake and
 * owns the TLS socketpair and connections. This fixture adds the UDS socketpair and the
 * HandoffSession that the tests drive.
 */
class HandoffSessionTLSFixture : public ServiceContextTest, public HandoffTlsState {
public:
    void setUp() override {
        ServiceContextTest::setUp();

        // UDS socketpair (proxy <-> mongod):
        //   proxyUdsFd  is the proxy end. The test sends OP_HANDOFF through it. After the
        //               handoff (success or failure), proxyUdsFd reaches EOF when the session
        //               closes mongodUdsFd.
        //   mongodUdsFd is the mongod end. It is passed to HandoffSession as its initial fd.
        //               The session reads OP_HANDOFF here and closes it whether the handoff
        //               succeeds or fails.
        int udsFds[2];
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, udsFds), 0);
        mongodUdsFd = udsFds[0];  // mongod's HandoffSession end.
        proxyUdsFd = udsFds[1];   // proxy's end.

        session = std::make_shared<HandoffSession>(
            HandoffSession::Params{.fd = mongodUdsFd,
                                   .localAddress = std::filesystem::path("/dummy/mongod"),
                                   .transportLayer = nullptr,
                                   .acceptedOnLoadBalancedSocket = false,
                                   .acceptedOnPrioritySocket = false,
                                   .s2nConfig = deserConfig(),
                                   .posix = _posix});

        // The pre-auth process sends a PROXY header with the socket addresses TLV on every
        // connection that it hands off, and the session needs it to accept the client fd.
        setPosixSocketAddrs(kSocketAddrsPeerV4,
                            kSocketAddrsPeerPort,
                            kSocketAddrsListenerV4,
                            kSocketAddrsListenerPort);
        if (preludeInSetUp()) {
            auto header = buildProxyHeader(/*sniName=*/nullptr,
                                           /*subjectDN=*/nullptr,
                                           /*rolesBytes=*/nullptr,
                                           /*rolesLen=*/0);
            writeAll(proxyUdsFd, reinterpret_cast<const char*>(header.data()), header.size());
            session->prelude();
        }
    }

    void tearDown() override {
        if (session) {
            session->end();
            session.reset();
        }
        if (proxyUdsFd >= 0) {
            ::close(proxyUdsFd);
            proxyUdsFd = -1;
        }
    }

    /**
     * Blocks until the session closes its UDS end (signalling the handoff is complete), then
     * closes and invalidates proxyUdsFd. Used by tests to verify that session handoff closes
     * mongodUdsFd.
     */
    void waitForSessionHandoff() {
        char eofBuf;
        ASSERT_EQ(::recv(proxyUdsFd, &eofBuf, 1, 0), 0);
        ::close(proxyUdsFd);
        proxyUdsFd = -1;
    }

protected:
    std::shared_ptr<HandoffSession> session;
    int proxyUdsFd = -1;
    int mongodUdsFd = -1;  // HandoffSession is responsible for closing this file.

    /**
     * Whether setUp() sends the default PROXY header and runs prelude(). Fixtures whose tests send
     * their own header override this to return false.
     */
    virtual bool preludeInSetUp() const {
        return true;
    }

    /**
     * Stubs the mock POSIX getpeername and getsockname, which the session calls on the client fd
     * after the handoff, to report the given IPv4 or IPv6 addresses. The scope ids only apply to
     * IPv6. The fixture's client fd is an AF_UNIX socketpair, which has no such addresses.
     */
    void setPosixSocketAddrs(const std::string& peerAddr,
                             int peerPort,
                             const std::string& localAddr,
                             int localPort,
                             uint32_t peerScopeId = 0,
                             uint32_t localScopeId = 0) {
        const auto fill =
            [](const std::string& addr, int port, uint32_t scopeId, sockaddr* out, socklen_t* len) {
                sockaddr_storage storage{};
                if (isIpv6Address(addr)) {
                    auto* sin6 = reinterpret_cast<sockaddr_in6*>(&storage);
                    sin6->sin6_family = AF_INET6;
                    sin6->sin6_port = htons(port);
                    sin6->sin6_scope_id = scopeId;
                    ASSERT_EQ(::inet_pton(AF_INET6, addr.c_str(), &sin6->sin6_addr), 1);
                    *len = sizeof(sockaddr_in6);
                } else {
                    auto* sin = reinterpret_cast<sockaddr_in*>(&storage);
                    sin->sin_family = AF_INET;
                    sin->sin_port = htons(port);
                    ASSERT_EQ(::inet_pton(AF_INET, addr.c_str(), &sin->sin_addr), 1);
                    *len = sizeof(sockaddr_in);
                }
                std::memcpy(out, &storage, *len);
            };
        posix().onGetpeername = [=](int, sockaddr* out, socklen_t* len) {
            fill(peerAddr, peerPort, peerScopeId, out, len);
            return 0;
        };
        posix().onGetsockname = [=](int, sockaddr* out, socklen_t* len) {
            fill(localAddr, localPort, localScopeId, out, len);
            return 0;
        };
    }

    MockPOSIXInterface& posix() {
        return _posix;
    }

private:
    MockPOSIXInterface _posix;
};

//
// Handoff transition: the handoff protocol's success path and s2n-level failure path.
//

class HandoffSessionHandoffTransitionTest : public HandoffSessionTLSFixture {};

/**
 * A valid OP_HANDOFF transitions the session to TLS mode and causes proxyUdsFd to reach EOF.
 */
TEST_F(HandoffSessionHandoffTransitionTest, SuccessfulHandoff) {
    otel::metrics::OtelMetricsCapturer capturer;
    const auto numSuccessfulHandoffsBefore =
        getHandoffServerStatusMetric(HandoffOutcome::Succeeded);
    const boost::optional<int64_t> otelSuccessfulHandoffsBefore = capturer.canReadMetrics()
        ? boost::make_optional(capturer.readInt64Counter(
              otel::metrics::MetricNames::kNetworkConnectionHandoffsSucceeded))
        : boost::none;

    serializeConnection();
    Message handoffMsg = buildSessionHandoffMessage(serializedState, extraCleartext);
    sendMessageWithFds(proxyUdsFd, handoffMsg, {proxyTlsFd});
    // The session receives a dup of proxyTlsFd via SCM_RIGHTS and uses it for TLS I/O.
    // Our copy is no longer needed.
    ::close(proxyTlsFd);
    proxyTlsFd = -1;

    // sourceMessage() processes the handoff inline, closes mongodUdsFd, then recurses and blocks
    // waiting for the first TLS message. Run it on a thread so we can confirm the handoff
    // completed (via EOF on proxyUdsFd) before sending the TLS message to unblock it.
    Message msg = makeMessage(dbMsg, BSON("hello" << 1));
    StatusWith<Message> result = Status(ErrorCodes::InternalError, "not set");
    std::thread t([&] { result = session->sourceMessage(); });

    waitForSessionHandoff();

    ASSERT_EQ(session->getState_forTest(), HandoffSession::State::TLS);
    ASSERT_TRUE(session->isConnected());

    // Send a TLS message to unblock sourceMessage().
    clientSend(msg);
    t.join();

    ASSERT_OK(result.getStatus());
    ASSERT_EQ(result.getValue().size(), msg.size());
    ASSERT_EQ(memcmp(result.getValue().buf(), msg.buf(), msg.size()), 0);
    ASSERT_EQ(session->getState_forTest(), HandoffSession::State::TLS);
    ASSERT_TRUE(session->isConnected());

    ASSERT_EQ(getHandoffServerStatusMetric(HandoffOutcome::Succeeded),
              numSuccessfulHandoffsBefore + 1);
    if (otelSuccessfulHandoffsBefore) {
        ASSERT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kNetworkConnectionHandoffsSucceeded),
                  *otelSuccessfulHandoffsBefore + 1);
    }
}

/**
 * After a successful handoff, remote() and local() reflect the addresses of the downstream client
 * TLS connection, not the unix domain socket addresses from the connection accepted by the
 * transport layer.
 */
TEST_F(HandoffSessionHandoffTransitionTest, SuccessfulHandoffUpdatesEndpoints) {
    ASSERT_EQ(session->remote(), HostAndPort("anonymous unix socket"));
    ASSERT_EQ(session->local(), HostAndPort("/dummy/mongod"));

    serializeConnection();
    Message handoffMsg = buildSessionHandoffMessage(serializedState, extraCleartext);
    sendMessageWithFds(proxyUdsFd, handoffMsg, {proxyTlsFd});
    ::close(proxyTlsFd);
    proxyTlsFd = -1;

    StatusWith<Message> result = Status(ErrorCodes::InternalError, "not set");
    std::thread t([&] { result = session->sourceMessage(); });

    waitForSessionHandoff();

    clientSend(makeMessage(dbMsg, BSON("ping" << 1)));
    t.join();
    ASSERT_OK(result.getStatus());

    // The TLS socketpair is unnamed (AF_UNIX, not bound to a path), so getpeername/getsockname
    // return an implementation-defined address. Assert NE rather than exact values.
    ASSERT_NE(session->remote(), HostAndPort("proxy", 0));
    ASSERT_NE(session->local(), HostAndPort("mongod", 0));
}

/**
 * OP_HANDOFF with corrupt s2n state causes sourceMessage() to return InternalError.
 * The received client fd is closed. The session is left disconnected.
 */
TEST_F(HandoffSessionHandoffTransitionTest, FailedHandoffWithCorruptState) {
    otel::metrics::OtelMetricsCapturer capturer;
    const auto numFailedHandoffsBefore = getHandoffServerStatusMetric(HandoffOutcome::Failed);
    const boost::optional<int64_t> otelFailedHandoffsBefore = capturer.canReadMetrics()
        ? boost::make_optional(capturer.readInt64Counter(
              otel::metrics::MetricNames::kNetworkConnectionHandoffsFailed))
        : boost::none;

    // Use a pipe instead of proxyTlsFd to verify the session closes its received client fd on
    // failure. isConnected() only confirms mongodUdsFd was closed. A raw recv on clientTlsFd
    // would bypass the live s2n session that setUp established. A pipe has no such baggage.
    // When the session closes its dup of pipeWrite, pipeRead sees EOF.
    int pipeFds[2];
    ASSERT_EQ(::pipe(pipeFds), 0) << "pipe failed: " << errorMessage(lastSocketError());
    int pipeRead = pipeFds[0];
    int pipeWrite = pipeFds[1];

    serializeConnection();
    const std::vector<uint8_t> corruptState(serializedState.size(), 0xDE);
    const std::vector<uint8_t> extraCleartext;
    Message handoffMsg = buildSessionHandoffMessage(corruptState, extraCleartext);
    sendMessageWithFds(proxyUdsFd, handoffMsg, {pipeWrite});
    // Close our copy so the session's dup is the only remaining write-end reference. When the
    // session closes its dup on failure, the write end becomes fully closed and pipeRead sees
    // EOF. If we kept our copy open, pipeRead would never see EOF and the check below would hang.
    ::close(pipeWrite);

    auto result = session->sourceMessage();
    ASSERT_EQ(result.getStatus().code(), ErrorCodes::InternalError);
    ASSERT_FALSE(session->isConnected());

    waitForSessionHandoff();

    // Verify that the session closed the received client fd on failure by checking for EOF
    // on the pipe read end. Our copy of pipeWrite is already closed, so EOF means the
    // session's dup is gone too.
    int flags = ::fcntl(pipeRead, F_GETFL, 0);
    ASSERT_EQ(::fcntl(pipeRead, F_SETFL, flags | O_NONBLOCK), 0);
    char buf;
    ssize_t n = ::read(pipeRead, &buf, 1);
    ASSERT_EQ(n, 0) << "received fd was not closed by the session";
    ::close(pipeRead);

    ASSERT_EQ(getHandoffServerStatusMetric(HandoffOutcome::Failed), numFailedHandoffsBefore + 1);
    if (otelFailedHandoffsBefore) {
        ASSERT_EQ(
            capturer.readInt64Counter(otel::metrics::MetricNames::kNetworkConnectionHandoffsFailed),
            *otelFailedHandoffsBefore + 1);
    }
}

/**
 * Snapshot of the per-version TLS counters reported by serverStatus's transportSecurity section.
 */
struct TLSVersionCountsSnapshot {
    long long tls10;
    long long tls11;
    long long tls12;
    long long tls13;
    long long tlsUnknown;

    static TLSVersionCountsSnapshot take() {
        const auto& counts = TLSVersionCounts::get(getGlobalServiceContext());
        return {.tls10 = counts.tls10.load(),
                .tls11 = counts.tls11.load(),
                .tls12 = counts.tls12.load(),
                .tls13 = counts.tls13.load(),
                .tlsUnknown = counts.tlsUnknown.load()};
    }

    void assertAllZero() const {
        ASSERT_EQ(tls10, 0);
        ASSERT_EQ(tls11, 0);
        ASSERT_EQ(tls12, 0);
        ASSERT_EQ(tls13, 0);
        ASSERT_EQ(tlsUnknown, 0);
    }
};

/**
 * A successful handoff counts the connection under the TLS version that the pre-auth process
 * negotiated with the client, as a connection accepted directly by mongod/s would be.
 */
TEST_F(HandoffSessionHandoffTransitionTest, SuccessfulHandoffRecordsTLSVersion) {
    // HandoffTlsState's cipher preferences cap the handshake at TLS 1.2.
    ASSERT_EQ(s2n_connection_get_actual_protocol_version(serverConn), S2N_TLS12);
    TLSVersionCountsSnapshot::take().assertAllZero();

    serializeConnection();
    Message handoffMsg = buildSessionHandoffMessage(serializedState, extraCleartext);
    sendMessageWithFds(proxyUdsFd, handoffMsg, {proxyTlsFd});
    ::close(proxyTlsFd);
    proxyTlsFd = -1;

    StatusWith<Message> result = Status(ErrorCodes::InternalError, "not set");
    std::thread t([&] { result = session->sourceMessage(); });

    waitForSessionHandoff();

    clientSend(makeMessage(dbMsg, BSON("ping" << 1)));
    t.join();
    ASSERT_OK(result.getStatus());

    const auto after = TLSVersionCountsSnapshot::take();
    ASSERT_EQ(after.tls10, 0);
    ASSERT_EQ(after.tls11, 0);
    ASSERT_EQ(after.tls12, 1);
    ASSERT_EQ(after.tls13, 0);
    ASSERT_EQ(after.tlsUnknown, 0);
}

/**
 * A failed handoff does not count the connection under any TLS version.
 */
TEST_F(HandoffSessionHandoffTransitionTest, FailedHandoffDoesNotRecordTLSVersion) {
    TLSVersionCountsSnapshot::take().assertAllZero();

    serializeConnection();
    const std::vector<uint8_t> corruptState(serializedState.size(), 0xDE);
    Message handoffMsg = buildSessionHandoffMessage(corruptState, {});
    sendMessageWithFds(proxyUdsFd, handoffMsg, {proxyTlsFd});
    ::close(proxyTlsFd);
    proxyTlsFd = -1;

    ASSERT_EQ(session->sourceMessage().getStatus().code(), ErrorCodes::InternalError);
    waitForSessionHandoff();

    TLSVersionCountsSnapshot::take().assertAllZero();
}

/**
 * If there is decrypted data remaining in the proxy's s2n connection, then it is sent alongside the
 * serialized connection state in OP_HANDOFF.
 * The server session then uses the remaining data as the prefix of the next Message obtained from
 * sourceMessage().
 * If the extra data contained only part of a Message, then the sourceMessage() invocation that
 * processed the OP_HANDOFF will consume the Message part sent and then block waiting for the rest
 * of the data.
 * If we then send the rest of the data, sourceMessage() will return the complete Message.
 * The following set of parameterized tests send zero or more full messages, followed by possibly a
 * partial message and then subsequently the rest of it.
 */
enum class PartialMessageExtent {
    None,
    OneByte,
    HeaderMinusOneByte,
    Header,
    HeaderPlusOneByte,
    SizeMinusOneByte,
};

class HandoffSessionHandoffTransitionParamTest
    : public HandoffSessionHandoffTransitionTest,
      public ::testing::WithParamInterface<std::tuple<int, PartialMessageExtent>> {};

TEST_P(HandoffSessionHandoffTransitionParamTest, ExtraCleartextContainsPartialMessage) {
    // numFullMessages is the number of full messages in the extra data. We additionally send one
    // message beforehand so that the proxy has something to receive.
    // partialMessageExtent is how much of an extra message will be at the end of the extra data.
    // See the INSTANTIATE_TEST_SUITE_P macros below this TEST_P.
    const auto [numFullMessages, partialMessageExtent] = GetParam();
    std::vector<Message> fullMessages;
    Message partialMessage;
    size_t partialMessagePrefixSize = 0;
    std::vector<iovec> chunks;
    for (int i = 0; i < numFullMessages + 1; ++i) {
        fullMessages.push_back(
            makeMessage(dbMsg, BSON("ping" << (i + 1) << "padding" << std::vector<char>(i + 1))));
        chunks.push_back(fromMessage(fullMessages.back()));
    }
    if (partialMessageExtent != PartialMessageExtent::None) {
        partialMessage = makeMessage(dbMsg, BSON("hello" << 1));
        chunks.push_back(fromMessage(partialMessage));
        switch (partialMessageExtent) {
            case PartialMessageExtent::OneByte:
                partialMessagePrefixSize = 1;
                break;
            case PartialMessageExtent::HeaderMinusOneByte:
                partialMessagePrefixSize = sizeof(MSGHEADER::Value) - 1;
                break;
            case PartialMessageExtent::Header:
                partialMessagePrefixSize = sizeof(MSGHEADER::Value);
                break;
            case PartialMessageExtent::HeaderPlusOneByte:
                partialMessagePrefixSize = sizeof(MSGHEADER::Value) + 1;
                break;
            case PartialMessageExtent::SizeMinusOneByte:
                partialMessagePrefixSize = partialMessage.size() - 1;
                break;
            default:
                MONGO_UNREACHABLE;
        }
        chunks.back().iov_len = partialMessagePrefixSize;
    }

    clientSend(chunks);

    const Message firstReceived = serverReceive(fullMessages.front().size());
    ASSERT_EQ(firstReceived.size(), fullMessages.front().size());
    ASSERT_EQ(memcmp(firstReceived.buf(), fullMessages.front().buf(), fullMessages.front().size()),
              0);

    // The remaining messages and optional partial message are now in the proxy's s2n peek buffer,
    // since they all fit in one TLS record.
    // That data will be sent to the server as `extraCleartext`.
    serializeConnection();
    size_t fullExtraMessagesTotalSize = 0;
    for (size_t i = 1; i < fullMessages.size(); ++i) {
        fullExtraMessagesTotalSize += fullMessages[i].size();
    }
    ASSERT_EQ(extraCleartext.size(), fullExtraMessagesTotalSize + partialMessagePrefixSize);

    Message handoffMsg = buildSessionHandoffMessage(serializedState, extraCleartext);
    sendMessageWithFds(proxyUdsFd, handoffMsg, {proxyTlsFd});
    // The session receives a dup of proxyTlsFd via SCM_RIGHTS and uses it for TLS I/O.
    // Our copy is no longer needed.
    ::close(proxyTlsFd);
    proxyTlsFd = -1;

    std::vector<StatusWith<Message>> results;
    std::thread t([&] {
        for (int i = 0; i < numFullMessages; ++i) {
            results.push_back(session->sourceMessage());
        }
        if (partialMessageExtent != PartialMessageExtent::None) {
            results.push_back(session->sourceMessage());
        }
    });

    waitForSessionHandoff();

    ASSERT_EQ(session->getState_forTest(), HandoffSession::State::TLS);
    ASSERT_TRUE(session->isConnected());

    if (partialMessageExtent != PartialMessageExtent::None) {
        // Send the rest of the partially sent message.
        clientSend(partialMessage.buf() + partialMessagePrefixSize,
                   partialMessage.size() - partialMessagePrefixSize);
    }

    t.join();

    ASSERT_EQ(results.size(),
              numFullMessages + (partialMessageExtent != PartialMessageExtent::None));
    auto sent = fullMessages.begin() + 1;
    auto received = results.begin();
    for (; sent != fullMessages.end() && received != results.end(); ++sent, ++received) {
        ASSERT_OK(received->getStatus());
        ASSERT_EQ(received->getValue().size(), sent->size());
        ASSERT_EQ(memcmp(received->getValue().buf(), sent->buf(), sent->size()), 0);
    }

    if (partialMessageExtent != PartialMessageExtent::None) {
        ASSERT_OK(results.back().getStatus());
        ASSERT_EQ(results.back().getValue().size(), partialMessage.size());
        ASSERT_EQ(
            memcmp(results.back().getValue().buf(), partialMessage.buf(), partialMessage.size()),
            0);
    }
}

INSTANTIATE_TEST_SUITE_P(FullAndPartialMessages,
                         HandoffSessionHandoffTransitionParamTest,
                         testing::Combine(testing::Values(1, 2),  // numFullMessages
                                          testing::Values(PartialMessageExtent::None,
                                                          PartialMessageExtent::OneByte,
                                                          PartialMessageExtent::HeaderMinusOneByte,
                                                          PartialMessageExtent::Header,
                                                          PartialMessageExtent::HeaderPlusOneByte,
                                                          PartialMessageExtent::SizeMinusOneByte)));

INSTANTIATE_TEST_SUITE_P(JustPartialMessages,
                         HandoffSessionHandoffTransitionParamTest,
                         testing::Combine(testing::Values(0),  // numFullMessages
                                          testing::Values(PartialMessageExtent::OneByte,
                                                          PartialMessageExtent::HeaderMinusOneByte,
                                                          PartialMessageExtent::Header,
                                                          PartialMessageExtent::HeaderPlusOneByte,
                                                          PartialMessageExtent::SizeMinusOneByte)));

/**
 * waitForData() returns OK immediately if there is unconsumed data available from a previous
 * OP_HANDOFF's extraCleartext field.
 */
TEST_F(HandoffSessionHandoffTransitionTest, WaitForDataConsidersExtraCleartext) {
    std::vector<Message> messages;
    std::vector<iovec> chunks;

    messages.push_back(makeMessage(dbMsg, BSON("ping" << 1)));
    chunks.push_back(fromMessage(messages.back()));

    messages.push_back(makeMessage(dbMsg, BSON("ping" << 2)));
    chunks.push_back(fromMessage(messages.back()));

    messages.push_back(makeMessage(dbMsg, BSON("ping" << 3)));
    chunks.push_back(fromMessage(messages.back()));

    clientSend(chunks);

    // Tell the proxy (the "server" end of the TLS connection) to receive one message's worth of
    // data. The remaining two messages, which were sent by the client along with the first message,
    // will fit in the same TLS record and so will be received and decoded by s2n-tls together with
    // the first. Those messages will be sent to the mongod session as "extraCleartext", below.
    const Message firstReceived = serverReceive(messages[0].size());
    ASSERT_EQ(firstReceived.size(), messages[0].size());
    ASSERT_EQ(memcmp(firstReceived.buf(), messages[0].buf(), messages[0].size()), 0);

    serializeConnection();
    ASSERT_EQ(extraCleartext.size(), messages[1].size() + messages[2].size());

    Message handoffMsg = buildSessionHandoffMessage(serializedState, extraCleartext);
    sendMessageWithFds(proxyUdsFd, handoffMsg, {proxyTlsFd});
    // The session receives a dup of proxyTlsFd via SCM_RIGHTS and uses it for TLS I/O.
    // Our copy is no longer needed.
    ::close(proxyTlsFd);
    proxyTlsFd = -1;

    // Source one message at mongod. This will trigger handoff, the second message will be retrieved
    // from extraCleartext, and the third message will remain in the session's unconsumed buffer.
    boost::optional<StatusWith<Message>> result;
    std::thread t([&] { result = session->sourceMessage(); });

    waitForSessionHandoff();
    t.join();
    ASSERT_EQ(session->getState_forTest(), HandoffSession::State::TLS);

    ASSERT_TRUE(result.has_value());
    ASSERT_OK(result->getStatus());
    ASSERT_EQ(result->getValue().size(), messages[1].size());
    ASSERT_EQ(memcmp(result->getValue().buf(), messages[1].buf(), messages[1].size()), 0);

    // `session->waitForData()` should return OK immediately, because there's data in the
    // unconsumed buffer.
    // To detect whether `session->waitForData()` is hanging, have a thread call
    // `session->waitForData()` and submit the result to a promise/future. Then the test driver
    // thread can await the value with a timeout. Ending the session will unblock waitForData if
    // it's hanging, so in any case end the session and join the thread at the end of the current
    // scope.
    std::promise<Status> promise;
    std::future<Status> future = promise.get_future();
    std::thread waiter{[&]() {
        promise.set_value(session->waitForData());
    }};
    ScopeGuard guard{[&]() {
        session->end();  // wake up the waiter if it hasn't finished
        waiter.join();
    }};
    ASSERT_NE(future.wait_for(std::chrono::seconds(1)), std::future_status::timeout);
    ASSERT_OK(future.get());

    const StatusWith<Message> lastMessage = session->sourceMessage();
    ASSERT_OK(lastMessage.getStatus());
    ASSERT_EQ(lastMessage.getValue().size(), messages[2].size());
    ASSERT_EQ(memcmp(lastMessage.getValue().buf(), messages[2].buf(), messages[2].size()), 0);
}

/**
 * waitForData() returns OK immediately if there is decrypted but unconsumed data available in the
 * s2n-tls connection's s2n_peek().
 */
TEST_F(HandoffSessionHandoffTransitionTest, WaitForDataConsidersS2nPeek) {
    serializeConnection();
    ASSERT_EQ(extraCleartext.size(), 0);
    Message handoffMsg = buildSessionHandoffMessage(serializedState, extraCleartext);
    sendMessageWithFds(proxyUdsFd, handoffMsg, {proxyTlsFd});
    // The session receives a dup of proxyTlsFd via SCM_RIGHTS and uses it for TLS I/O.
    // Our copy is no longer needed. Now the client and the session are talking directly.
    ::close(proxyTlsFd);
    proxyTlsFd = -1;

    // Source one message at mongod. This will trigger handoff, and the session will block waiting
    // for the next message in TLS mode.
    // We'll then have the client send two messages at once such that they both fit in one TLS
    // record. The session will return the first message, and the second message will be in the
    // session's s2n_peek().
    boost::optional<StatusWith<Message>> result;
    std::thread t([&] { result = session->sourceMessage(); });

    waitForSessionHandoff();

    std::vector<Message> messages;
    std::vector<iovec> chunks;

    messages.push_back(makeMessage(dbMsg, BSON("ping" << 1)));
    chunks.push_back(fromMessage(messages.back()));

    messages.push_back(makeMessage(dbMsg, BSON("ping" << 2)));
    chunks.push_back(fromMessage(messages.back()));

    clientSend(chunks);
    t.join();
    ASSERT_EQ(session->getState_forTest(), HandoffSession::State::TLS);

    ASSERT_TRUE(result.has_value());
    ASSERT_OK(result->getStatus());
    ASSERT_EQ(result->getValue().size(), messages[0].size());
    ASSERT_EQ(memcmp(result->getValue().buf(), messages[0].buf(), messages[0].size()), 0);

    // `session->waitForData()` should return OK immediately, because there's data in the
    // s2n_peek().
    // To detect whether `session->waitForData()` is hanging, have a thread call
    // `session->waitForData()` and submit the result to a promise/future. Then the test driver
    // thread can await the value with a timeout. Ending the session will unblock waitForData if
    // it's hanging, so in any case end the session and join the thread at the end of the current
    // scope.
    std::promise<Status> promise;
    std::future<Status> future = promise.get_future();
    std::thread waiter{[&]() {
        promise.set_value(session->waitForData());
    }};
    ScopeGuard guard{[&]() {
        session->end();  // wake up the waiter if it hasn't finished
        waiter.join();
    }};
    ASSERT_NE(future.wait_for(std::chrono::seconds(1)), std::future_status::timeout);
    ASSERT_OK(future.get());

    const StatusWith<Message> lastMessage = session->sourceMessage();
    ASSERT_OK(lastMessage.getStatus());
    ASSERT_EQ(lastMessage.getValue().size(), messages[1].size());
    ASSERT_EQ(memcmp(lastMessage.getValue().buf(), messages[1].buf(), messages[1].size()), 0);
}

/**
 * If there is no decrypted data remaining in the proxy's s2n connection, then the OP_HANDOFF
 * "extraCleartext" can be omitted.
 * However, if it is included in the OP_HANDOFF body and is empty, the server will behave the same
 * as if the "extraCleartext" field were omitted.
 * This test case is almost identical to "SuccessfulHandoff".
 */
TEST_F(HandoffSessionHandoffTransitionTest, ExtraCleartextPresentButEmpty) {
    serializeConnection();

    // Here's where we differ from "SuccessfulHandoff": `.omitEmptyExtraCleartext = false`
    Message handoffMsg = buildSessionHandoffMessage(
        serializedState, extraCleartext, {.omitEmptyExtraCleartext = false});

    sendMessageWithFds(proxyUdsFd, handoffMsg, {proxyTlsFd});
    // The session receives a dup of proxyTlsFd via SCM_RIGHTS and uses it for TLS I/O.
    // Our copy is no longer needed.
    ::close(proxyTlsFd);
    proxyTlsFd = -1;

    // sourceMessage() processes the handoff inline, closes mongodUdsFd, then recurses and blocks
    // waiting for the first TLS message. Run it on a thread so we can confirm the handoff
    // completed (via EOF on proxyUdsFd) before sending the TLS message to unblock it.
    Message msg = makeMessage(dbMsg, BSON("hello" << 1));
    StatusWith<Message> result = Status(ErrorCodes::InternalError, "not set");
    std::thread t([&] { result = session->sourceMessage(); });

    waitForSessionHandoff();

    ASSERT_EQ(session->getState_forTest(), HandoffSession::State::TLS);
    ASSERT_TRUE(session->isConnected());

    // Send a TLS message to unblock sourceMessage().
    clientSend(msg);
    t.join();

    ASSERT_OK(result.getStatus());
    ASSERT_EQ(result.getValue().size(), msg.size());
    ASSERT_EQ(memcmp(result.getValue().buf(), msg.buf(), msg.size()), 0);
    ASSERT_EQ(session->getState_forTest(), HandoffSession::State::TLS);
    ASSERT_TRUE(session->isConnected());
}

/**
 * An OP_HANDOFF message whose header arrives in two fragments completes the handoff successfully.
 * The SCM_RIGHTS fd is attached to the first fragment, which is smaller than the message header,
 * so the fd arrives before the full header has been received.
 */
TEST_F(HandoffSessionHandoffTransitionTest, SuccessfulHandoffWithFragmentedHeader) {
    serializeConnection();
    Message handoffMsg = buildSessionHandoffMessage(serializedState, extraCleartext);

    StatusWith<Message> result = Status(ErrorCodes::InternalError, "not set");
    std::thread t([&] { result = session->sourceMessage(); });

    // Send the first 4 bytes of the header with the SCM_RIGHTS fd attached.
    constexpr size_t kFirstChunk = 4;
    {
        struct iovec iov;
        iov.iov_base = const_cast<char*>(handoffMsg.buf());
        iov.iov_len = kFirstChunk;

        char controlBuf[CMSG_SPACE(sizeof(int))];
        memset(controlBuf, 0, sizeof(controlBuf));

        struct msghdr hdr;
        memset(&hdr, 0, sizeof(hdr));
        hdr.msg_iov = &iov;
        hdr.msg_iovlen = 1;
        hdr.msg_control = controlBuf;
        hdr.msg_controllen = sizeof(controlBuf);

        struct cmsghdr* cmsg = CMSG_FIRSTHDR(&hdr);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cmsg), &proxyTlsFd, sizeof(int));

        ssize_t n;
        do {
            n = ::sendmsg(proxyUdsFd, &hdr, 0);
        } while (n < 0 && errno == EINTR);
        ASSERT_GT(n, 0) << "sendmsg failed: " << errorMessage(lastSocketError());
        ASSERT_EQ(n, static_cast<ssize_t>(kFirstChunk)) << "sendmsg sent less than expected";
        // Wait for the session thread to consume the first chunk.
        waitUntilDataConsumed(mongodUdsFd, std::chrono::seconds(1));
    }
    ::close(proxyTlsFd);
    proxyTlsFd = -1;

    // Send the remaining header bytes and full body.
    writeAll(proxyUdsFd,
             handoffMsg.buf() + kFirstChunk,
             static_cast<size_t>(handoffMsg.size()) - kFirstChunk);

    waitForSessionHandoff();
    ASSERT_EQ(session->getState_forTest(), HandoffSession::State::TLS);

    Message msg = makeMessage(dbMsg, BSON("hello" << 1));
    clientSend(msg);
    t.join();

    ASSERT_OK(result.getStatus());
    ASSERT_EQ(result.getValue().size(), msg.size());
    ASSERT_EQ(memcmp(result.getValue().buf(), msg.buf(), msg.size()), 0);
}

/**
 * Fixture for post-handoff tests. Inherits HandoffSessionTLSFixture and drives the handoff to
 * completion in setUp. Tests communicate with the session via clientConn.
 */
class HandoffSessionPostHandoffFixture : public HandoffSessionTLSFixture {
public:
    void setUp() override {
        HandoffSessionTLSFixture::setUp();

        serializeConnection();
        // Send OP_HANDOFF to the session.
        Message handoffMsg = buildSessionHandoffMessage(serializedState, extraCleartext);
        sendMessageWithFds(proxyUdsFd, handoffMsg, {proxyTlsFd});
        // The session receives a dup of proxyTlsFd via SCM_RIGHTS and uses it for TLS I/O.
        // Our copy is no longer needed.
        ::close(proxyTlsFd);
        proxyTlsFd = -1;

        // sourceMessage() processes the handoff inline, closes mongodUdsFd, then recurses and
        // blocks waiting for the first TLS message. Run it on a thread so we can confirm the
        // handoff completed (via EOF on proxyUdsFd) before sending the TLS message to unblock it.
        StatusWith<Message> result = Status(ErrorCodes::InternalError, "not set");
        std::thread t([&] { result = session->sourceMessage(); });

        waitForSessionHandoff();

        // Send a message to unblock sourceMessage(), then join.
        clientSend(makeMessage(dbMsg, BSON("ping" << 1)));
        t.join();
        ASSERT_OK(result.getStatus());
    }
};

//
// Post-handoff: message behavior in TLS mode.
//

class HandoffSessionPostHandoffMessageTest : public HandoffSessionPostHandoffFixture {};

/**
 * appendToBSON() includes the session id, TLS state, and updated remote/local addresses after the
 * handoff.
 */
TEST_F(HandoffSessionPostHandoffMessageTest, AppendToBSONIncludesSessionInfo) {
    BSONObjBuilder bb;
    session->appendToBSON(bb);
    auto obj = bb.obj();
    ASSERT_TRUE(obj.hasField("id"));
    ASSERT_EQ(obj.getStringField("state"), "tls");
    ASSERT_TRUE(obj.hasField("remote"));
    ASSERT_TRUE(obj.hasField("local"));
    ASSERT_NE(obj.getStringField("remote"), "proxy:0");
    ASSERT_NE(obj.getStringField("local"), "mongod:0");
}

/** sourceMessage() returns the message. */
TEST_F(HandoffSessionPostHandoffMessageTest, SourceMessageReturnsMessage) {
    Message msg = makeMessage(dbMsg, BSON("hello" << 1));
    std::thread sender([&] { clientSend(msg); });

    auto result = session->sourceMessage();
    sender.join();

    ASSERT_OK(result.getStatus());
    ASSERT_EQ(result.getValue().size(), msg.size());
    ASSERT_EQ(memcmp(result.getValue().buf(), msg.buf(), msg.size()), 0);
}

/** Several messages sent back-to-back are sourced in order. */
TEST_F(HandoffSessionPostHandoffMessageTest, SourceMessagePreservesOrder) {
    std::vector<Message> sent;
    for (int i = 0; i < 3; ++i) {
        sent.push_back(makeMessage(dbMsg, BSON("n" << i)));
    }

    std::thread sender([&] {
        for (const auto& m : sent)
            clientSend(m);
    });

    for (const auto& m : sent) {
        auto result = session->sourceMessage();
        ASSERT_OK(result.getStatus());
        ASSERT_EQ(result.getValue().size(), m.size());
        ASSERT_EQ(memcmp(result.getValue().buf(), m.buf(), m.size()), 0);
    }
    sender.join();
}

/** sourceMessage() succeeds on a message with no body beyond the header. */
TEST_F(HandoffSessionPostHandoffMessageTest, SourceMessageWithNoBody) {
    MSGHEADER::Value header;
    MsgData::View view(reinterpret_cast<char*>(&header));
    view.setLen(sizeof(MSGHEADER::Value));
    view.setId(nextMessageId());
    view.setResponseToMsgId(0);
    view.setOperation(dbMsg);

    auto buf = SharedBuffer::allocate(sizeof(MSGHEADER::Value));
    memcpy(buf.get(), &header, sizeof(MSGHEADER::Value));
    Message msg(std::move(buf));

    std::thread sender([&] { clientSend(msg); });
    auto result = session->sourceMessage();
    sender.join();

    ASSERT_OK(result.getStatus());
    ASSERT_EQ(result.getValue().size(), static_cast<int>(sizeof(MSGHEADER::Value)));
    ASSERT_EQ(memcmp(result.getValue().buf(), &header, sizeof(MSGHEADER::Value)), 0);
}

/** sourceMessage() reassembles a message delivered in small chunks. */
TEST_F(HandoffSessionPostHandoffMessageTest, SourceMessageReassemblesFragmentedMessage) {
    Message msg = makeMessage(dbMsg, BSON("payload" << std::string(64, 'x')));
    const int totalSize = msg.size();

    std::thread sender([&] {
        constexpr size_t kChunk = 7;
        size_t off = 0;
        while (off < static_cast<size_t>(totalSize)) {
            size_t n = std::min(kChunk, static_cast<size_t>(totalSize) - off);
            clientSend(msg.buf() + off, n);
            off += n;
            // Wait for `sourceMessage()` to consume the data we just sent.
            const auto timeout = std::chrono::seconds(1);
            waitUntilDataConsumed(proxyTlsFd, timeout);
        }
    });

    auto result = session->sourceMessage();
    sender.join();

    ASSERT_OK(result.getStatus());
    ASSERT_EQ(result.getValue().size(), totalSize);
    ASSERT_EQ(memcmp(result.getValue().buf(), msg.buf(), totalSize), 0);
}

/** sinkMessage() delivers a message to the peer. */
TEST_F(HandoffSessionPostHandoffMessageTest, SinkMessageDeliversMessage) {
    Message msg = makeMessage(dbMsg, BSON("reply" << 1));
    int msgSize = msg.size();
    std::vector<char> original(msg.buf(), msg.buf() + msgSize);
    ASSERT_OK(session->sinkMessage(std::move(msg)));

    Message received = clientReceive(msgSize);
    ASSERT_EQ(received.size(), msgSize);
    ASSERT_EQ(memcmp(received.buf(), original.data(), msgSize), 0);
}

/** sourceMessage() rejects a header whose length is below the minimum. */
TEST_F(HandoffSessionPostHandoffMessageTest, SourceMessageRejectsTooSmallLength) {
    MSGHEADER::Value header;
    MsgData::View view(reinterpret_cast<char*>(&header));
    view.setLen(static_cast<int32_t>(sizeof(MSGHEADER::Value)) - 1);
    view.setId(nextMessageId());
    view.setResponseToMsgId(0);
    view.setOperation(dbMsg);

    std::thread sender(
        [&] { clientSend(reinterpret_cast<const char*>(&header), sizeof(MSGHEADER::Value)); });
    auto result = session->sourceMessage();
    sender.join();

    ASSERT_EQ(result.getStatus().code(), ErrorCodes::ProtocolError);
}

/** sourceMessage() rejects a header whose length exceeds MaxMessageSizeBytes. */
TEST_F(HandoffSessionPostHandoffMessageTest, SourceMessageRejectsTooLargeLength) {
    MSGHEADER::Value header;
    MsgData::View view(reinterpret_cast<char*>(&header));
    view.setLen(static_cast<int32_t>(MaxMessageSizeBytes) + 1);
    view.setId(nextMessageId());
    view.setResponseToMsgId(0);
    view.setOperation(dbMsg);

    std::thread sender(
        [&] { clientSend(reinterpret_cast<const char*>(&header), sizeof(MSGHEADER::Value)); });
    auto result = session->sourceMessage();
    sender.join();

    ASSERT_EQ(result.getStatus().code(), ErrorCodes::ProtocolError);
}

/** sourceMessage() fails when the peer closes the connection. */
TEST_F(HandoffSessionPostHandoffMessageTest, SourceMessageFailsOnPeerDisconnect) {
    ::close(clientTlsFd);
    clientTlsFd = -1;

    ASSERT_EQ(session->sourceMessage().getStatus().code(), ErrorCodes::SocketException);
    ASSERT_FALSE(session->isConnected());
}

/** sinkMessage() fails when the peer closes the connection. */
TEST_F(HandoffSessionPostHandoffMessageTest, SinkMessageFailsOnPeerDisconnect) {
    ::close(clientTlsFd);
    clientTlsFd = -1;

    ASSERT_EQ(session->sinkMessage(makeMessage(dbMsg, BSON("ping" << 1))).code(),
              ErrorCodes::SocketException);
    ASSERT_FALSE(session->isConnected());
}

//
// Post-handoff: session termination in TLS mode.
//

class HandoffSessionPostHandoffEndSessionTest : public HandoffSessionPostHandoffFixture {};

/** end() disconnects the session and closes the client TLS fd. */
TEST_F(HandoffSessionPostHandoffEndSessionTest, EndDisconnectsSessionAndClosesClientTlsFd) {
    session->end();
    ASSERT_FALSE(session->isConnected());

    // Verify that the session closed the received client fd by draining clientTlsFd until EOF.
    char buf[256];
    ssize_t n;
    do {
        n = ::recv(clientTlsFd, buf, sizeof(buf), 0);
    } while (n > 0);
    ASSERT_EQ(n, 0) << "client TLS fd was not closed by end()";
}

/** end() is idempotent. */
TEST_F(HandoffSessionPostHandoffEndSessionTest, EndIsIdempotent) {
    session->end();
    session->end();
    ASSERT_FALSE(session->isConnected());
}

/** sourceMessage() after end() fails. */
TEST_F(HandoffSessionPostHandoffEndSessionTest, SourceMessageAfterEndFails) {
    session->end();
    ASSERT_EQ(session->sourceMessage().getStatus().code(), ErrorCodes::SocketException);
}

/** sinkMessage() after end() fails. */
TEST_F(HandoffSessionPostHandoffEndSessionTest, SinkMessageAfterEndFails) {
    session->end();
    ASSERT_EQ(session->sinkMessage(makeMessage(dbMsg, BSON("a" << 1))).code(),
              ErrorCodes::SocketException);
}

/** waitForData() after end() succeeds immediately instead of blocking. */
TEST_F(HandoffSessionPostHandoffEndSessionTest, WaitForDataAfterEndSucceeds) {
    session->end();
    ASSERT_OK(session->waitForData());
}

/**
 * waitForData() returns OK after peer shutdown(SHUT_WR) with no data — the EOF is readable.
 * The subsequent sourceMessage() fails because there is no data.
 */
TEST_F(HandoffSessionPostHandoffEndSessionTest,
       WaitForDataSucceedsAfterPeerShutdownWriteWithNoData) {
    ::shutdown(clientTlsFd, SHUT_WR);
    ASSERT_OK(session->waitForData());
    ASSERT_EQ(session->sourceMessage().getStatus().code(), ErrorCodes::SocketException);
}

/**
 * waitForData() returns OK after peer shutdown(SHUT_WR) with data — the data is readable.
 * The subsequent sourceMessage() succeeds.
 */
TEST_F(HandoffSessionPostHandoffEndSessionTest, WaitForDataSucceedsAfterPeerShutdownWriteWithData) {
    Message msg = makeMessage(dbMsg, BSON("ping" << 1));
    clientSend(msg);
    ::shutdown(clientTlsFd, SHUT_WR);
    ASSERT_OK(session->waitForData());
    ASSERT_OK(session->sourceMessage());
}

/**
 * waitForData() returns OK after peer close() with no data — the EOF is readable.
 * The subsequent sourceMessage() fails because there is no data.
 */
TEST_F(HandoffSessionPostHandoffEndSessionTest, WaitForDataSucceedsAfterPeerCloseWithNoData) {
    ::close(clientTlsFd);
    clientTlsFd = -1;
    ASSERT_OK(session->waitForData());
    ASSERT_EQ(session->sourceMessage().getStatus().code(), ErrorCodes::SocketException);
}

/**
 * waitForData() returns OK after peer close() with data — the data is readable.
 * The subsequent sourceMessage() succeeds.
 */
TEST_F(HandoffSessionPostHandoffEndSessionTest, WaitForDataSucceedsAfterPeerCloseWithData) {
    Message msg = makeMessage(dbMsg, BSON("ping" << 1));
    clientSend(msg);
    ::close(clientTlsFd);
    clientTlsFd = -1;
    ASSERT_OK(session->waitForData());
    ASSERT_OK(session->sourceMessage());
}

/**
 * end() called concurrently with a blocked waitForData() must wake the blocked poll()
 * immediately. Without ::shutdown(SHUT_RDWR) before ::close(), Linux does not unblock a
 * concurrent poll() on close() alone.
 */
TEST_F(HandoffSessionPostHandoffEndSessionTest, EndUnblocksBlockedWaitForData) {
    ThreadSleepOneTimeNotification sync;

    posix().onPoll = [&](::pollfd fds[], nfds_t nfds, int timeoutMillis) {
        sync.notifyAboutToSleep();
        return ::poll(fds, nfds, timeoutMillis);
    };

    auto fut = std::async(std::launch::async, [&] { return session->waitForData(); });

    // Wait until waitForData() enters poll(), then verify that end() wakes it up.
    sync.waitForEnterSleep(std::chrono::seconds(1));

    session->end();
    ASSERT_EQ(fut.wait_for(std::chrono::seconds(5)), std::future_status::ready)
        << "end() failed to unblock waitForData()";
    ASSERT_OK(fut.get());
}

//
// Proxy header: PROXY v2 header parsing, TLV application, and post-handoff persistence.
//

/**
 * Appends a TLV with the given type and value to a PROXY v2 header, and updates the header's
 * length field. Used to hand-craft socket addresses TLVs that buildProxyHeader does not produce.
 */
void appendTlvToHeader(std::vector<uint8_t>& header,
                       uint8_t type,
                       const std::vector<uint8_t>& value) {
    constexpr size_t kFixedHeaderSize = 16;
    const auto tlv = proxy_protocol_test_util::makeTlv(type, value);
    header.insert(header.end(), tlv.begin(), tlv.end());
    const size_t payloadLen = header.size() - kFixedHeaderSize;
    header[14] = static_cast<uint8_t>(payloadLen >> 8);
    header[15] = static_cast<uint8_t>(payloadLen & 0xFF);
}

/**
 * Like makeTestIpv6SocketAddrsValue, but the peer is kSocketAddrsLinkLocalPeerV6 with the given
 * scope id.
 */
std::vector<uint8_t> makeLinkLocalIpv6SocketAddrsValue(uint8_t peerScopeId) {
    return proxy_protocol_test_util::makeSocketAddrsTlvValue(kSocketAddrsLinkLocalPeerV6,
                                                             kSocketAddrsPeerPort,
                                                             kSocketAddrsListenerV6,
                                                             kSocketAddrsListenerPort,
                                                             peerScopeId,
                                                             /*listenerScopeId=*/0);
}

using enum SocketAddrsTlvMode;

class HandoffSessionProxyHeaderTest : public HandoffSessionTLSFixture {
protected:
    // "prefer" is the default mode, so any test that does not set a mode runs in it, and
    // buildProxyHeader includes the TLV by default.
    unittest::ServerParameterGuard _socketAddrsTlvMode{"proxyUnixSocketSocketAddrsTlvMode",
                                                       std::string(toString(kPrefer))};

    bool preludeInSetUp() const override {
        return false;
    }

    /** Sends the given PROXY header to the unix domain socket of the pre-auth process. */
    void sendRawProxyHeader(const std::vector<uint8_t>& header) {
        writeAll(proxyUdsFd, reinterpret_cast<const char*>(header.data()), header.size());
    }

    /**
     * Sends a non-LOCAL header with no SNI or client certificate TLVs. It includes a socket
     * addresses TLV with kSocketAddrsPeerV4 and kSocketAddrsListenerV4 unless includeSocketAddrs is
     * false.
     */
    void sendDefaultProxyHeader(bool includeSocketAddrs = true) {
        sendRawProxyHeader(buildProxyHeader(/*sniName=*/nullptr,
                                            /*subjectDN=*/nullptr,
                                            /*rolesBytes=*/nullptr,
                                            /*rolesLen=*/0,
                                            includeSocketAddrs));
    }

    /**
     * Sends a LOCAL header with no address block. It includes a NOOP TLV, and a socket addresses
     * TLV with socketAddrsValue unless it is boost::none.
     */
    void sendLocalProxyHeader(const boost::optional<std::vector<uint8_t>>& socketAddrsValue) {
        // Header with the LOCAL command and no address block. appendTlvToHeader sets the length
        // bytes.
        std::vector<uint8_t> header(kProxyV2Signature.begin(), kProxyV2Signature.end());
        header.insert(header.end(),
                      {proxy_protocol_test_util::kProxyV2LocalCommand,
                       proxy_protocol_test_util::kProxyV2UnspecFamily,
                       0x00,
                       0x00});
        // The server rejects an empty TLV block, so the header needs a NOOP TLV.
        appendTlvToHeader(header, proxy_protocol_test_util::kProxyTlvTypeNoop, {0x00});
        if (socketAddrsValue) {
            appendTlvToHeader(header, kProxyProtocolTypeSocketAddrs, *socketAddrsValue);
        }
        sendRawProxyHeader(header);
    }

    /**
     * Sends a non-LOCAL header with no SNI or client certificate TLVs. Its socket addresses TLV has
     * the given value, and no other socket addresses TLV is included.
     */
    void sendSocketAddrsProxyHeader(const std::vector<uint8_t>& value) {
        auto header = buildProxyHeader(/*sniName=*/nullptr,
                                       /*subjectDN=*/nullptr,
                                       /*rolesBytes=*/nullptr,
                                       /*rolesLen=*/0,
                                       /*includeSocketAddrs=*/false);
        appendTlvToHeader(header, kProxyProtocolTypeSocketAddrs, value);
        sendRawProxyHeader(header);
    }

    /** Serializes the TLS connection, and sends the OP_HANDOFF message with the client fd. */
    void sendHandoffMessage() {
        serializeConnection();
        sendMessageWithFds(
            proxyUdsFd, buildSessionHandoffMessage(serializedState, extraCleartext), {proxyTlsFd});
        ::close(proxyTlsFd);
        proxyTlsFd = -1;
    }

    void driveHandoff() {
        sendHandoffMessage();

        StatusWith<Message> result = Status(ErrorCodes::InternalError, "not set");
        std::thread t([&] { result = session->sourceMessage(); });

        waitForSessionHandoff();
        clientSend(makeMessage(dbMsg, BSON("ping" << 1)));
        t.join();
        ASSERT_OK(result.getStatus());
        ASSERT_EQ(session->getState_forTest(), HandoffSession::State::TLS);
    }
};

/**
 * A stream that does not begin with the PROXY v2 signature prefix is rejected with ProtocolError.
 */
TEST_F(HandoffSessionProxyHeaderTest, RejectsNonProxyStream) {
    std::vector<char> notProxyHeader(16, 'A');
    writeAll(proxyUdsFd, notProxyHeader.data(), notProxyHeader.size());

    ASSERT_THROWS_CODE(session->prelude(), DBException, ErrorCodes::ProtocolError);
}

/** A PROXY v1 header is rejected with a clear error indicating only v2 is supported. */
TEST_F(HandoffSessionProxyHeaderTest, RejectsProxyV1Header) {
    // PROXY v1 header starts with "PROXY TCP4 " followed by addresses.
    std::string v1Header = "PROXY TCP4 203.0.113.9 198.51.100.1 5555 27017\r\n";
    writeAll(proxyUdsFd, v1Header.data(), v1Header.size());

    ASSERT_THROWS_CODE_AND_WHAT(
        session->prelude(),
        DBException,
        ErrorCodes::ProtocolError,
        "Proxy UDS connection sent a PROXY v1 header. Only PROXY v2 is supported");
}

/**
 * A declared addr_len that exceeds proxyUnixSocketMaximumHeaderSize is rejected with
 * ProtocolError before any address bytes are read.
 */
TEST_F(HandoffSessionProxyHeaderTest, RejectsOversizedProxyHeader) {
    // Build a 16-byte fixed header with the correct v2 signature prefix (bytes 0-3) and addr_len
    // (bytes 14-15) set to 0xFFFF = 65535, far above the 4096-byte proxyUnixSocketMaximumHeaderSize
    // default. All other bytes are zeroed.
    std::vector<char> header(16, '\x00');
    header[0] = '\x0D';
    header[1] = '\x0A';
    header[2] = '\x0D';
    header[3] = '\x0A';
    header[14] = '\xFF';
    header[15] = '\xFF';
    writeAll(proxyUdsFd, header.data(), header.size());

    ASSERT_THROWS_CODE(session->prelude(), DBException, ErrorCodes::ProtocolError);
}

/**
 * A correct 4-byte signature prefix followed by an invalid full header signature is rejected with
 * FailedToParse.
 */
TEST_F(HandoffSessionProxyHeaderTest, RejectsUnparseableProxyHeader) {
    // Bytes 4-13, which should contain the rest of the 12-byte signature, are zeroed, so
    // parseProxyProtocolHeader rejects the full header. addr_len (bytes 14-15) is 0.
    std::vector<char> header(16, '\x00');
    header[0] = '\x0D';
    header[1] = '\x0A';
    header[2] = '\x0D';
    header[3] = '\x0A';
    writeAll(proxyUdsFd, header.data(), header.size());

    ASSERT_THROWS_CODE(session->prelude(), DBException, ErrorCodes::FailedToParse);
}

/** No SNI or client-cert TLVs. SSLPeerInfo is null both before and after handoff. */
TEST_F(HandoffSessionProxyHeaderTest, ProxyHeaderNoSNIOrCert) {
    auto header = buildProxyHeader(
        /*sniName=*/nullptr, /*subjectDN=*/nullptr, /*rolesBytes=*/nullptr, /*rolesLen=*/0);
    writeAll(proxyUdsFd, reinterpret_cast<const char*>(header.data()), header.size());

    ASSERT_NO_THROW(session->prelude());
    ASSERT_FALSE(SSLPeerInfo::forSession(std::shared_ptr<transport::Session>(session)));

    driveHandoff();
    ASSERT_FALSE(SSLPeerInfo::forSession(std::shared_ptr<transport::Session>(session)));
}

/**
 * SNI TLV (AUTHORITY) present, no client cert. SSLPeerInfo has sniName and empty subject, both
 * before and after handoff.
 */
TEST_F(HandoffSessionProxyHeaderTest, ProxyHeaderWithSNINoCert) {
    auto header = buildProxyHeader(/*sniName=*/kTestSniName,
                                   /*subjectDN=*/nullptr,
                                   /*rolesBytes=*/nullptr,
                                   /*rolesLen=*/0);
    writeAll(proxyUdsFd, reinterpret_cast<const char*>(header.data()), header.size());

    auto validatePeerInfo = [&] {
        auto peerInfo = SSLPeerInfo::forSession(std::shared_ptr<transport::Session>(session));
        ASSERT_TRUE(peerInfo);
        ASSERT_TRUE(peerInfo->sniName().has_value());
        ASSERT_EQ(peerInfo->sniName().value(), kTestSniName);
        ASSERT_TRUE(peerInfo->subjectName().empty());
        ASSERT_TRUE(peerInfo->roles().empty());
    };

    ASSERT_NO_THROW(session->prelude());
    validatePeerInfo();

    driveHandoff();
    validatePeerInfo();
}

/**
 * SNI TLV and SSL TLV block (DN + roles sub-TLVs). SSLPeerInfo has sniName, subjectName, and
 * roles, both before and after handoff.
 */
TEST_F(HandoffSessionProxyHeaderTest, ProxyHeaderWithSNIAndCert) {
    // DER-encoded role data for a single role: role="role_name", db="Third field".
    static constexpr uint8_t roleDer[] = {
        0x31, 0x1a, 0x30, 0x18, 0x0c, 0x09, 0x72, 0x6f, 0x6c, 0x65, 0x5f, 0x6e, 0x61, 0x6d,
        0x65, 0x0c, 0x0b, 0x54, 0x68, 0x69, 0x72, 0x64, 0x20, 0x66, 0x69, 0x65, 0x6c, 0x64};
    auto header = buildProxyHeader(/*sniName=*/kTestSniName,
                                   /*subjectDN=*/"CN=customClient,O=customOrg",
                                   /*rolesBytes=*/roleDer,
                                   /*rolesLen=*/sizeof(roleDer));
    writeAll(proxyUdsFd, reinterpret_cast<const char*>(header.data()), header.size());

    auto validatePeerInfo = [&] {
        auto peerInfo = SSLPeerInfo::forSession(std::shared_ptr<transport::Session>(session));
        ASSERT_TRUE(peerInfo);
        ASSERT_EQ(peerInfo->sniName().value(), kTestSniName);
        auto swCN = peerInfo->subjectName().getOID("2.5.4.3");
        ASSERT_OK(swCN.getStatus());
        ASSERT_EQ(swCN.getValue(), "customClient");
        auto swO = peerInfo->subjectName().getOID("2.5.4.10");
        ASSERT_OK(swO.getStatus());
        ASSERT_EQ(swO.getValue(), "customOrg");
        ASSERT_EQ(peerInfo->roles().size(), 1u);
        ASSERT_EQ(peerInfo->roles().begin()->getRole(), "role_name");
        ASSERT_EQ(peerInfo->roles().begin()->getDB(), "Third field");
    };

    ASSERT_NO_THROW(session->prelude());
    validatePeerInfo();

    driveHandoff();
    validatePeerInfo();
}

/**
 * A PROXY v2 header delivered in two separate sends is reassembled correctly.
 * SSLPeerInfo is set as expected after the handoff.
 */
TEST_F(HandoffSessionProxyHeaderTest, ProxyHeaderArrivesFragmented) {
    auto preludeFuture = std::async(std::launch::async, [&] { session->prelude(); });
    auto header = buildProxyHeader(/*sniName=*/kTestSniName,
                                   /*subjectDN=*/nullptr,
                                   /*rolesBytes=*/nullptr,
                                   /*rolesLen=*/0);
    ASSERT_FALSE(header.empty());

    // Send the first quarter, pause, then send the rest.
    size_t firstChunk = header.size() / 4;
    writeAll(proxyUdsFd, reinterpret_cast<const char*>(header.data()), firstChunk);

    // Wait for `Session::prelude()` to consume the first chunk.
    waitUntilDataConsumed(mongodUdsFd, std::chrono::seconds(1));

    writeAll(proxyUdsFd,
             reinterpret_cast<const char*>(header.data() + firstChunk),
             header.size() - firstChunk);

    auto validatePeerInfo = [&] {
        auto peerInfo = SSLPeerInfo::forSession(std::shared_ptr<transport::Session>(session));
        ASSERT_TRUE(peerInfo);
        ASSERT_EQ(peerInfo->sniName().value(), kTestSniName);
    };

    ASSERT_NO_THROW(preludeFuture.get());
    validatePeerInfo();

    driveHandoff();
    validatePeerInfo();
}

/**
 * A PROXY v2 header written immediately before a message: the header is consumed exactly,
 * with no header bytes leaking into the message stream.
 */
TEST_F(HandoffSessionProxyHeaderTest, ProxyHeaderBoundaryIsRespected) {
    auto header = buildProxyHeader(/*sniName=*/kTestSniName,
                                   /*subjectDN=*/nullptr,
                                   /*rolesBytes=*/nullptr,
                                   /*rolesLen=*/0);
    Message msg = makeMessage(dbMsg, BSON("ping" << 1));

    // Write both in one shot so they arrive together in the socket buffer.
    writeAll(proxyUdsFd, reinterpret_cast<const char*>(header.data()), header.size());
    writeAll(proxyUdsFd, msg.buf(), msg.size());

    ASSERT_NO_THROW(session->prelude());
    auto peerInfo = SSLPeerInfo::forSession(std::shared_ptr<transport::Session>(session));
    ASSERT_TRUE(peerInfo);
    ASSERT_EQ(peerInfo->sniName().value(), kTestSniName);

    auto result = session->sourceMessage();
    ASSERT_OK(result.getStatus());
    ASSERT_EQ(result.getValue().size(), msg.size());
    ASSERT_EQ(memcmp(result.getValue().buf(), msg.buf(), msg.size()), 0);
}

/** A peer that closes before sending anything causes prelude() to throw SocketException. */
TEST_F(HandoffSessionProxyHeaderTest, FailsOnPeerClose) {
    ::close(proxyUdsFd);
    proxyUdsFd = -1;

    ASSERT_THROWS_CODE(session->prelude(), DBException, ErrorCodes::SocketException);
}

/**
 * end() called while blocked waiting for the proxy header unblocks the session thread promptly.
 * Mirrors EndUnblocksBlockedWaitForData but for the proxy-header read path.
 */
TEST_F(HandoffSessionProxyHeaderTest, EndUnblocksProxyHeaderRead) {
    ThreadSleepOneTimeNotification sync;

    posix().onPoll = [&](::pollfd fds[], nfds_t nfds, int timeoutMillis) {
        sync.notifyAboutToSleep();
        return ::poll(fds, nfds, timeoutMillis);
    };

    auto fut = std::async(std::launch::async, [&] {
        ASSERT_THROWS_CODE(session->prelude(), DBException, ErrorCodes::SocketException);
    });

    // Wait for prelude() to enter the blocking poll(). Then verify that end() unblocks it.
    sync.waitForEnterSleep(std::chrono::seconds(1));

    session->end();
    ASSERT_EQ(fut.wait_for(std::chrono::seconds(5)), std::future_status::ready)
        << "end() failed to unblock proxy header read";
    fut.get();
}

/**
 * Peer sends a partial signature prefix (3 of 5 bytes) and then stalls. prelude() must report
 * NetworkTimeout, not SocketException. Contrast with ProxyProtocolTimeoutDuringAddressBlockRead,
 * where the peer sends enough to identify the protocol version but stalls on the address block.
 */
TEST_F(HandoffSessionProxyHeaderTest, ProxyProtocolTimeoutDuringPeek) {
    unittest::ServerParameterGuard timeoutParam{"proxyProtocolTimeoutSecs", 1};

    // Send only 3 bytes (fewer than kProxyPeekSize=5) then stall.
    static constexpr char kPartialHeader[] = {'\x0D', '\x0A', '\x0D'};
    writeAll(proxyUdsFd, kPartialHeader, sizeof(kPartialHeader));

    ASSERT_THROWS_CODE(session->prelude(), DBException, ErrorCodes::NetworkTimeout);
}

/**
 * Peer sends a complete fixed header declaring a 12-byte address block but never sends the
 * address bytes. prelude() must report NetworkTimeout. Contrast with
 * ProxyProtocolTimeoutDuringPeek, where the stall happens before the protocol version can even
 * be identified.
 */
TEST_F(HandoffSessionProxyHeaderTest, ProxyProtocolTimeoutDuringAddressBlockRead) {
    unittest::ServerParameterGuard timeoutParam{"proxyProtocolTimeoutSecs", 1};

    // Build only the 16-byte fixed header: correct v2 signature, addr_len = 12 (IPv4 addr block),
    // but never send the addr block so the read blocks until the proxy timeout fires.
    static constexpr uint8_t proxyV2Signature[12] = {
        0x0D, 0x0A, 0x0D, 0x0A, 0x00, 0x0D, 0x0A, 0x51, 0x55, 0x49, 0x54, 0x0A};
    std::vector<uint8_t> header;
    header.insert(header.end(), proxyV2Signature, proxyV2Signature + 12);
    header.push_back(0x21);  // ver=2, cmd=PROXY
    header.push_back(0x11);  // TCP over IPv4
    header.push_back(0x00);
    header.push_back(0x0C);  // addr_len = 12
    writeAll(proxyUdsFd, reinterpret_cast<const char*>(header.data()), header.size());

    ASSERT_THROWS_CODE(session->prelude(), DBException, ErrorCodes::NetworkTimeout);
}

/**
 * With proxyProtocolTimeoutSecs=0, a complete header already in the kernel buffer is parsed
 * successfully.
 */
TEST_F(HandoffSessionProxyHeaderTest, ZeroProxyProtocolTimeoutSucceedsIfHeaderAlreadyBuffered) {
    unittest::ServerParameterGuard timeoutParam{"proxyProtocolTimeoutSecs", 0};

    auto header = buildProxyHeader(nullptr, nullptr, nullptr, 0);
    writeAll(proxyUdsFd, reinterpret_cast<const char*>(header.data()), header.size());

    ASSERT_NO_THROW(session->prelude());
    ASSERT_TRUE(session->isConnected());
}

/**
 * With proxyProtocolTimeoutSecs=0, prelude() must return NetworkTimeout immediately when the
 * addr block is withheld instead of hang waiting for the full header.
 */
TEST_F(HandoffSessionProxyHeaderTest, ZeroProxyProtocolTimeoutFailsIfHeaderNotAlreadyBuffered) {
    unittest::ServerParameterGuard timeoutParam{"proxyProtocolTimeoutSecs", 0};

    // Send only the 16-byte fixed header with addr_len=12, but never send the addr block.
    static constexpr uint8_t proxyV2Signature[12] = {
        0x0D, 0x0A, 0x0D, 0x0A, 0x00, 0x0D, 0x0A, 0x51, 0x55, 0x49, 0x54, 0x0A};
    std::vector<uint8_t> header;
    header.insert(header.end(), proxyV2Signature, proxyV2Signature + 12);
    header.push_back(0x21);  // ver=2, cmd=PROXY
    header.push_back(0x11);  // TCP over IPv4
    header.push_back(0x00);
    header.push_back(0x0C);  // addr_len = 12
    writeAll(proxyUdsFd, reinterpret_cast<const char*>(header.data()), header.size());

    auto fut = std::async(std::launch::async, [&] {
        ASSERT_THROWS_CODE(session->prelude(), DBException, ErrorCodes::NetworkTimeout);
    });

    ASSERT_EQ(fut.wait_for(std::chrono::seconds(5)), std::future_status::ready)
        << "prelude() hung; SO_RCVTIMEO={0,0} may have disabled the recv timeout";
    fut.get();
}

/**
 * With proxyProtocolTimeoutSecs=0, prelude() returns NetworkTimeout immediately when only a
 * partial signature prefix is buffered and the sender stalls before completing the header.
 */
TEST_F(HandoffSessionProxyHeaderTest, ZeroProxyProtocolTimeoutFailsIfSignaturePrefixIsPartial) {
    unittest::ServerParameterGuard timeoutParam{"proxyProtocolTimeoutSecs", 0};

    static constexpr char kPartialHeader[] = {'\x0D', '\x0A', '\x0D'};
    writeAll(proxyUdsFd, kPartialHeader, sizeof(kPartialHeader));

    ASSERT_THROWS_CODE(session->prelude(), DBException, ErrorCodes::NetworkTimeout);
}

/**
 * With proxyProtocolTimeoutSecs=0, prelude() returns NetworkTimeout immediately when no data
 * is present. poll() with a 0ms timeout does not block, so the read expires on the first check.
 */
TEST_F(HandoffSessionProxyHeaderTest, ZeroProxyProtocolTimeoutFailsIfSocketIsEmpty) {
    unittest::ServerParameterGuard timeoutParam{"proxyProtocolTimeoutSecs", 0};

    ASSERT_THROWS_CODE(session->prelude(), DBException, ErrorCodes::NetworkTimeout);
}

/**
 * The proxy protocol read timeout must not outlive prelude().
 */
TEST_F(HandoffSessionProxyHeaderTest, ProxyProtocolTimeoutNotLeftOnSocketAfterPrelude) {
    unittest::ServerParameterGuard timeoutParam{"proxyProtocolTimeoutSecs", 1};

    const ::timeval noTimeout = {};
    ::timeval firstTimeout;
    ::timeval lastTimeout;
    int timeoutCount = 0;
    posix().onSetsockopt = [&](int socket,
                               int level,
                               int option_name,
                               const void* option_value,
                               socklen_t option_len) {
        if (level == SOL_SOCKET && option_name == SO_RCVTIMEO) {
            ASSERT_EQ(option_len, sizeof(::timeval));
            std::memcpy(&lastTimeout, option_value, option_len);
            if (++timeoutCount == 1) {
                firstTimeout = lastTimeout;
            }
        }
        return ::setsockopt(socket, level, option_name, option_value, option_len);
    };

    auto header = buildProxyHeader(
        /*sniName=*/nullptr, /*subjectDN=*/nullptr, /*rolesBytes=*/nullptr, /*rolesLen=*/0);
    writeAll(proxyUdsFd, reinterpret_cast<const char*>(header.data()), header.size());
    ASSERT_NO_THROW(session->prelude());

    const auto toDuration = [](const ::timeval& timeout) {
        return std::chrono::seconds(timeout.tv_sec) + std::chrono::microseconds(timeout.tv_usec);
    };

    ASSERT_EQ(timeoutCount, 2);
    ASSERT_NE(toDuration(firstTimeout), toDuration(noTimeout));
    ASSERT_EQ(toDuration(lastTimeout), toDuration(noTimeout));
}

/**
 * Before prelude(), getSourceRemoteEndpoint() returns the unix domain socket "address" of the
 * secure frontend process.
 * After prelude(), it returns the proxied client IP from the PROXY header, and handoff does not
 * change it.
 */
TEST_F(HandoffSessionProxyHeaderTest, GetSourceRemoteEndpointReturnsProxiedAddress) {
    ASSERT_EQ(session->getSourceRemoteEndpoint(), HostAndPort("anonymous unix socket"));

    auto header = buildProxyHeader(
        /*sniName=*/nullptr, /*subjectDN=*/nullptr, /*rolesBytes=*/nullptr, /*rolesLen=*/0);
    writeAll(proxyUdsFd, reinterpret_cast<const char*>(header.data()), header.size());
    ASSERT_NO_THROW(session->prelude());

    ASSERT_EQ(session->getSourceRemoteEndpoint().host(), kAddrBlockSrcV4);
    ASSERT_EQ(session->getSourceRemoteEndpoint().port(), kAddrBlockSrcPort);

    driveHandoff();

    ASSERT_EQ(session->getSourceRemoteEndpoint().host(), kAddrBlockSrcV4);
    ASSERT_EQ(session->getSourceRemoteEndpoint().port(), kAddrBlockSrcPort);
}

/**
 * When the PROXY v2 header uses the LOCAL command (no address block), getSourceRemoteEndpoint()
 * falls back to remote() both before and after handoff.
 */
TEST_F(HandoffSessionProxyHeaderTest, GetSourceRemoteEndpointFallsBackToRemoteWhenNoAddressBlock) {
    // Build a LOCAL command header (ver=2, cmd=LOCAL, fam=UNSPEC) with no address block.
    // Includes a NOOP TLV to satisfy MongoDB's requirement of a non-empty TLV block.
    static constexpr uint8_t kLocalHeader[] = {
        // 12-byte signature
        0x0D, 0x0A, 0x0D, 0x0A, 0x00, 0x0D, 0x0A, 0x51, 0x55, 0x49, 0x54, 0x0A,
        0x20,                    // ver=2, cmd=LOCAL
        0x00,                    // fam=UNSPEC
        0x00, 0x04,              // addr_len=4 (just the NOOP TLV below)
        0x04, 0x00, 0x01, 0x00,  // NOOP TLV
    };
    writeAll(proxyUdsFd, reinterpret_cast<const char*>(kLocalHeader), sizeof(kLocalHeader));
    ASSERT_NO_THROW(session->prelude());

    ASSERT_EQ(session->getSourceRemoteEndpoint(), session->remote());

    driveHandoff();

    ASSERT_EQ(session->getSourceRemoteEndpoint(), session->remote());
}

/**
 * getProxiedDstEndpoint() returns none before prelude(), and the PROXY header's address block
 * destination after prelude(). This is what the proxy in front of this process reports as the
 * address the client connected to, so it is not used for the restriction environment, which takes
 * the listener from the socket addresses TLV.
 */
TEST_F(HandoffSessionProxyHeaderTest, GetProxiedDstEndpointReturnsHeaderDestination) {
    ASSERT_FALSE(session->getProxiedDstEndpoint());

    sendDefaultProxyHeader();
    ASSERT_NO_THROW(session->prelude());

    const auto dst = session->getProxiedDstEndpoint();
    ASSERT_TRUE(dst);
    ASSERT_EQ(dst->host(), kAddrBlockDstV4);
    ASSERT_EQ(dst->port(), kAddrBlockDstPort);
}

/** A LOCAL header has no address block, so getProxiedDstEndpoint() returns none after prelude(). */
TEST_F(HandoffSessionProxyHeaderTest, GetProxiedDstEndpointIsNoneForLocalHeader) {
    sendLocalProxyHeader(boost::none);
    ASSERT_NO_THROW(session->prelude());
    ASSERT_FALSE(session->getProxiedDstEndpoint());
}

/** An expected address of the restriction environment. A port of 0 means it is not checked. */
struct ExpectedEndpoint {
    std::string addr;
    uint16_t port;
};

const ExpectedEndpoint kNoEndpoint{"(NONE)", 0};
// The peer and listener in the socket addresses TLV.
const ExpectedEndpoint kSocketAddrsPeer{kSocketAddrsPeerV4, kSocketAddrsPeerPort};
const ExpectedEndpoint kSocketAddrsListener{kSocketAddrsListenerV4, kSocketAddrsListenerPort};
// The source in the PROXY header's address block.
const ExpectedEndpoint kAddrBlockSource{kAddrBlockSrcV4, kAddrBlockSrcPort};
// The peer and listener used by tests as the fd addresses to verify that the socket addresses TLV
// is not used.
const ExpectedEndpoint kOtherPeer{kSocketAddrsOtherPeerV4, kSocketAddrsPeerPort};
const ExpectedEndpoint kOtherListener{kSocketAddrsOtherListenerV4, kSocketAddrsListenerPort};

/** The client source and the server address that the restriction environment is expected to have.
 */
struct ExpectedAuthEnvironment {
    ExpectedEndpoint source;
    ExpectedEndpoint server;
};

/** The restriction environment that is expected after prelude(), and after the handoff. */
struct ExpectedAuthEnvironmentsByStage {
    ExpectedAuthEnvironment afterPrelude;
    ExpectedAuthEnvironment afterHandoff;
};

/** Whether the header contains the socket addresses TLV. */
enum class SocketAddrsTlvPresence {
    kAbsent,
    kPresent,
};

using enum SocketAddrsTlvPresence;

// Returns `s` with its first letter capitalized, for a test name.
std::string capitalized(std::string_view s) {
    std::string out(s);
    out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

struct SocketAddrsTlvModeParam {
    // The proxyUnixSocketSocketAddrsTlvMode server parameter.
    SocketAddrsTlvMode tlvMode;
    // The clientSourceAuthenticationRestrictionMode server parameter, "peer" or "origin".
    std::string clientSourceMode;
    SocketAddrsTlvPresence socketAddrsTlv;
    ExpectedAuthEnvironmentsByStage expected;
};

class HandoffSessionAuthEnvironmentTest : public HandoffSessionProxyHeaderTest {
protected:
    void assertAuthEnvironment(const ExpectedEndpoint& source, const ExpectedEndpoint& server) {
        const auto& env = session->getAuthEnvironment();
        ASSERT_EQ(env.getClientSource().getAddr(), source.addr);
        ASSERT_EQ(env.getServerAddress().getAddr(), server.addr);
        if (source.port) {
            ASSERT_EQ(env.getClientSource().getPort(), source.port);
        }
        if (server.port) {
            ASSERT_EQ(env.getServerAddress().getPort(), server.port);
        }
    }
};

class HandoffSessionAuthEnvironmentNonLocalAcceptTest
    : public HandoffSessionAuthEnvironmentTest,
      public ::testing::WithParamInterface<SocketAddrsTlvModeParam> {};

/**
 * Each combination of the mode, the restriction mode, and whether the header contains the socket
 * addresses TLV builds the restriction environment from the TLV in prelude(), or from the client fd
 * after the handoff. Each row gives the expected endpoints explicitly.
 */
TEST_P(HandoffSessionAuthEnvironmentNonLocalAcceptTest, BuildsAuthEnvironment) {
    const auto& param = GetParam();
    unittest::ServerParameterGuard mode{"proxyUnixSocketSocketAddrsTlvMode",
                                        std::string(toString(param.tlvMode))};
    unittest::ServerParameterGuard restrictionMode{"clientSourceAuthenticationRestrictionMode",
                                                   param.clientSourceMode};
    assertAuthEnvironment(kNoEndpoint, kNoEndpoint);

    sendDefaultProxyHeader(param.socketAddrsTlv == kPresent);
    ASSERT_NO_THROW(session->prelude());
    assertAuthEnvironment(param.expected.afterPrelude.source, param.expected.afterPrelude.server);

    // If prelude() built the environment from the TLV, the handoff checks the client fd against it,
    // so the fd must report the TLV's addresses. Otherwise the fd reports other addresses, to show
    // that the environment comes from the fd.
    const bool tlvUsed = param.expected.afterPrelude.source.addr != kNoEndpoint.addr;
    if (tlvUsed) {
        setPosixSocketAddrs(kSocketAddrsPeerV4,
                            kSocketAddrsPeerPort,
                            kSocketAddrsListenerV4,
                            kSocketAddrsListenerPort);
    } else {
        setPosixSocketAddrs(kSocketAddrsOtherPeerV4,
                            kSocketAddrsPeerPort,
                            kSocketAddrsOtherListenerV4,
                            kSocketAddrsListenerPort);
    }
    driveHandoff();
    assertAuthEnvironment(param.expected.afterHandoff.source, param.expected.afterHandoff.server);
}

INSTANTIATE_TEST_SUITE_P(
    AuthEnvironmentSources,
    HandoffSessionAuthEnvironmentNonLocalAcceptTest,
    ::testing::Values(
        // "ignore" never uses the TLV, so the environment comes from the client fd.
        SocketAddrsTlvModeParam{.tlvMode = kIgnore,
                                .clientSourceMode = "peer",
                                .socketAddrsTlv = kPresent,
                                .expected = {.afterPrelude = {kNoEndpoint, kNoEndpoint},
                                             .afterHandoff = {kOtherPeer, kOtherListener}}},
        SocketAddrsTlvModeParam{.tlvMode = kIgnore,
                                .clientSourceMode = "peer",
                                .socketAddrsTlv = kAbsent,
                                .expected = {.afterPrelude = {kNoEndpoint, kNoEndpoint},
                                             .afterHandoff = {kOtherPeer, kOtherListener}}},
        SocketAddrsTlvModeParam{.tlvMode = kIgnore,
                                .clientSourceMode = "origin",
                                .socketAddrsTlv = kPresent,
                                .expected = {.afterPrelude = {kNoEndpoint, kNoEndpoint},
                                             .afterHandoff = {kAddrBlockSource, kOtherListener}}},
        SocketAddrsTlvModeParam{.tlvMode = kIgnore,
                                .clientSourceMode = "origin",
                                .socketAddrsTlv = kAbsent,
                                .expected = {.afterPrelude = {kNoEndpoint, kNoEndpoint},
                                             .afterHandoff = {kAddrBlockSource, kOtherListener}}},
        // "prefer" uses the TLV if the header has it, and falls back to the client fd if not.
        SocketAddrsTlvModeParam{
            .tlvMode = kPrefer,
            .clientSourceMode = "peer",
            .socketAddrsTlv = kPresent,
            .expected = {.afterPrelude = {kSocketAddrsPeer, kSocketAddrsListener},
                         .afterHandoff = {kSocketAddrsPeer, kSocketAddrsListener}}},
        SocketAddrsTlvModeParam{.tlvMode = kPrefer,
                                .clientSourceMode = "peer",
                                .socketAddrsTlv = kAbsent,
                                .expected = {.afterPrelude = {kNoEndpoint, kNoEndpoint},
                                             .afterHandoff = {kOtherPeer, kOtherListener}}},
        SocketAddrsTlvModeParam{
            .tlvMode = kPrefer,
            .clientSourceMode = "origin",
            .socketAddrsTlv = kPresent,
            .expected = {.afterPrelude = {kAddrBlockSource, kSocketAddrsListener},
                         .afterHandoff = {kAddrBlockSource, kSocketAddrsListener}}},
        SocketAddrsTlvModeParam{.tlvMode = kPrefer,
                                .clientSourceMode = "origin",
                                .socketAddrsTlv = kAbsent,
                                .expected = {.afterPrelude = {kNoEndpoint, kNoEndpoint},
                                             .afterHandoff = {kAddrBlockSource, kOtherListener}}},
        // "require" uses the TLV. A header without it is rejected, which is tested separately.
        SocketAddrsTlvModeParam{
            .tlvMode = kRequire,
            .clientSourceMode = "peer",
            .socketAddrsTlv = kPresent,
            .expected = {.afterPrelude = {kSocketAddrsPeer, kSocketAddrsListener},
                         .afterHandoff = {kSocketAddrsPeer, kSocketAddrsListener}}},
        SocketAddrsTlvModeParam{
            .tlvMode = kRequire,
            .clientSourceMode = "origin",
            .socketAddrsTlv = kPresent,
            .expected = {.afterPrelude = {kAddrBlockSource, kSocketAddrsListener},
                         .afterHandoff = {kAddrBlockSource, kSocketAddrsListener}}}),
    [](const ::testing::TestParamInfo<SocketAddrsTlvModeParam>& info) {
        return capitalized(toString(info.param.tlvMode)) +
            capitalized(info.param.clientSourceMode) +
            (info.param.socketAddrsTlv == kPresent ? "WithTlv" : "WithoutTlv");
    });

class HandoffSessionAuthEnvironmentNonLocalRejectTest
    : public HandoffSessionProxyHeaderTest,
      public ::testing::WithParamInterface<std::string> {};

/**
 * In "require" mode, a client connection whose PROXY header has no socket addresses TLV fails in
 * prelude(), in either restriction mode.
 */
TEST_P(HandoffSessionAuthEnvironmentNonLocalRejectTest, PreludeFailsWithoutSocketAddrsTlv) {
    unittest::ServerParameterGuard requireTlv{"proxyUnixSocketSocketAddrsTlvMode",
                                              std::string(toString(kRequire))};
    unittest::ServerParameterGuard restrictionMode{"clientSourceAuthenticationRestrictionMode",
                                                   GetParam()};
    sendDefaultProxyHeader(/*includeSocketAddrs=*/false);
    ASSERT_THROWS_CODE(session->prelude(), DBException, ErrorCodes::ProtocolError);
}

INSTANTIATE_TEST_SUITE_P(AuthRestrictionModes,
                         HandoffSessionAuthEnvironmentNonLocalRejectTest,
                         ::testing::Values("peer", "origin"),
                         [](const ::testing::TestParamInfo<std::string>& info) {
                             return capitalized(info.param);
                         });

struct LocalHeaderParam {
    std::string name;
    SocketAddrsTlvMode tlvMode;
    // The socket addresses TLV that the LOCAL header contains, if any.
    boost::optional<std::vector<uint8_t>> tlvValue;
};

class HandoffSessionAuthEnvironmentLocalHeaderAcceptTest
    : public HandoffSessionAuthEnvironmentTest,
      public ::testing::WithParamInterface<LocalHeaderParam> {};

/**
 * A LOCAL header has no client. In "ignore" mode, prelude() accepts it with or without the socket
 * addresses TLV. In "prefer" and "require" mode, it accepts a LOCAL header without the TLV, which
 * is how the pre-auth process sends its own connections. An accepted header leaves the restriction
 * environment default until the handoff, which builds it from the client fd.
 */
TEST_P(HandoffSessionAuthEnvironmentLocalHeaderAcceptTest,
       PreludeAcceptsHeaderAndHandoffUsesClientFd) {
    const auto& param = GetParam();
    unittest::ServerParameterGuard mode{"proxyUnixSocketSocketAddrsTlvMode",
                                        std::string(toString(param.tlvMode))};
    unittest::ServerParameterGuard peerMode{"clientSourceAuthenticationRestrictionMode", "peer"};

    sendLocalProxyHeader(param.tlvValue);
    ASSERT_NO_THROW(session->prelude());
    assertAuthEnvironment(kNoEndpoint, kNoEndpoint);

    setPosixSocketAddrs(kSocketAddrsOtherPeerV4,
                        kSocketAddrsPeerPort,
                        kSocketAddrsOtherListenerV4,
                        kSocketAddrsListenerPort);
    driveHandoff();
    assertAuthEnvironment(kOtherPeer, kOtherListener);
}

INSTANTIATE_TEST_SUITE_P(
    TlvModeAndPresence,
    HandoffSessionAuthEnvironmentLocalHeaderAcceptTest,
    ::testing::Values(
        LocalHeaderParam{.name = "IgnoreWithoutTlv", .tlvMode = kIgnore, .tlvValue = boost::none},
        LocalHeaderParam{.name = "IgnoreWithTlv",
                         .tlvMode = kIgnore,
                         .tlvValue = makeTestIpv4SocketAddrsValue()},
        LocalHeaderParam{.name = "PreferWithoutTlv", .tlvMode = kPrefer, .tlvValue = boost::none},
        LocalHeaderParam{
            .name = "RequireWithoutTlv", .tlvMode = kRequire, .tlvValue = boost::none}),
    [](const ::testing::TestParamInfo<LocalHeaderParam>& info) { return info.param.name; });

class HandoffSessionAuthEnvironmentLocalHeaderRejectTest
    : public HandoffSessionAuthEnvironmentTest,
      public ::testing::WithParamInterface<SocketAddrsTlvMode> {};

/**
 * A LOCAL header with the socket addresses TLV is rejected in "prefer" and "require" mode, because
 * the TLV is not expected on a header with no client.
 */
TEST_P(HandoffSessionAuthEnvironmentLocalHeaderRejectTest,
       PreludeRejectsLocalHeaderWithSocketAddrsTlv) {
    unittest::ServerParameterGuard mode{"proxyUnixSocketSocketAddrsTlvMode",
                                        std::string(toString(GetParam()))};
    sendLocalProxyHeader(makeTestIpv4SocketAddrsValue());
    ASSERT_THROWS_CODE(session->prelude(), DBException, ErrorCodes::ProtocolError);
}

INSTANTIATE_TEST_SUITE_P(TlvModes,
                         HandoffSessionAuthEnvironmentLocalHeaderRejectTest,
                         ::testing::Values(kPrefer, kRequire),
                         [](const ::testing::TestParamInfo<SocketAddrsTlvMode>& info) {
                             return capitalized(toString(info.param));
                         });

class HandoffSessionAuthEnvironmentNonLocalIpv6AcceptTest
    : public HandoffSessionAuthEnvironmentTest,
      public ::testing::WithParamInterface<std::string> {};

/**
 * A socket addresses TLV with IPv6 addresses builds the restriction environment in prelude(). In
 * "peer" mode, the client source is the TLV peer. In "origin" mode, it is the source in the address
 * block. The listener is the TLV listener in both modes. The client fd matches the TLV, so the
 * handoff succeeds and the environment is unchanged.
 */
TEST_P(HandoffSessionAuthEnvironmentNonLocalIpv6AcceptTest, HandoffSucceedsWhenClientFdMatches) {
    const auto& restrictionMode = GetParam();
    unittest::ServerParameterGuard mode{"clientSourceAuthenticationRestrictionMode",
                                        restrictionMode};
    const ExpectedEndpoint source = restrictionMode == "peer"
        ? ExpectedEndpoint{kSocketAddrsPeerV6, kSocketAddrsPeerPort}
        : ExpectedEndpoint{kAddrBlockSrcV6, kAddrBlockSrcPort};
    const ExpectedEndpoint listenerV6{kSocketAddrsListenerV6, kSocketAddrsListenerPort};

    auto header = buildIpv6ProxyHeader();
    appendTlvToHeader(header, kProxyProtocolTypeSocketAddrs, makeTestIpv6SocketAddrsValue());
    sendRawProxyHeader(header);
    ASSERT_NO_THROW(session->prelude());
    assertAuthEnvironment(source, listenerV6);

    setPosixSocketAddrs(
        kSocketAddrsPeerV6, kSocketAddrsPeerPort, kSocketAddrsListenerV6, kSocketAddrsListenerPort);
    driveHandoff();
    assertAuthEnvironment(source, listenerV6);
}

/**
 * Without the socket addresses TLV, prelude() leaves the restriction environment unset, and the
 * handoff builds it from the client fd. In "peer" mode, the client source is the fd's peer, a
 * link-local address with a scope id. In "origin" mode, it is the source in the address block, and
 * the server address is the fd's local address.
 */
TEST_P(HandoffSessionAuthEnvironmentNonLocalIpv6AcceptTest, WithoutTlvHandoffUsesClientFd) {
    const auto& restrictionMode = GetParam();
    unittest::ServerParameterGuard tlvMode{"proxyUnixSocketSocketAddrsTlvMode",
                                           std::string(toString(kPrefer))};
    unittest::ServerParameterGuard mode{"clientSourceAuthenticationRestrictionMode",
                                        restrictionMode};

    // The unix socket requires a TLV in the header, so append a no-op TLV to the header.
    auto header = buildIpv6ProxyHeader();
    appendTlvToHeader(header, proxy_protocol_test_util::kProxyTlvTypeNoop, {0x00});
    sendRawProxyHeader(header);
    ASSERT_NO_THROW(session->prelude());
    assertAuthEnvironment(kNoEndpoint, kNoEndpoint);

    setPosixSocketAddrs(kSocketAddrsLinkLocalPeerV6,
                        kSocketAddrsPeerPort,
                        kSocketAddrsListenerV6,
                        kSocketAddrsListenerPort,
                        kSocketAddrsPeerScopeId);
    driveHandoff();

    const auto& env = session->getAuthEnvironment();
    if (restrictionMode == "peer") {
        // The environment keeps the fd's peer, including its scope id. The expected string comes
        // from the fd's peer rather than a literal, so the test doesn't depend on how the scope id
        // is printed. The scope id itself is checked below on the socket struct.
        ASSERT_EQ(env.getClientSource().getAddr(), session->remote().host());
        ASSERT_EQ(env.getClientSource().getPort(), kSocketAddrsPeerPort);
        const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(env.getClientSource().raw());
        ASSERT_EQ(sin6->sin6_family, AF_INET6);
        ASSERT_EQ(sin6->sin6_scope_id, kSocketAddrsPeerScopeId);
    } else {
        assertAuthEnvironment({kAddrBlockSrcV6, kAddrBlockSrcPort},
                              {kSocketAddrsListenerV6, kSocketAddrsListenerPort});
    }
    ASSERT_EQ(env.getServerAddress().getAddr(), kSocketAddrsListenerV6);
}

INSTANTIATE_TEST_SUITE_P(AuthRestrictionModes,
                         HandoffSessionAuthEnvironmentNonLocalIpv6AcceptTest,
                         ::testing::Values("peer", "origin"),
                         [](const ::testing::TestParamInfo<std::string>& info) {
                             return capitalized(info.param);
                         });

/**
 * The socket addresses TLV that the pre-auth process sends, and the addresses that the client fd
 * reports. The fd's addresses default to the ones in the IPv4 TLV, so each case sets only what it
 * changes.
 */
struct ClientFdMismatchParam {
    std::string name;
    std::vector<uint8_t> tlvValue = makeTestIpv4SocketAddrsValue();
    std::string peerAddr = kSocketAddrsPeerV4;
    int peerPort = kSocketAddrsPeerPort;
    std::string localAddr = kSocketAddrsListenerV4;
    int localPort = kSocketAddrsListenerPort;
    uint32_t peerScopeId = 0;
};

// The mode ("prefer" or "require") and the mismatch.
class HandoffSessionAuthEnvironmentClientFdMismatchTest
    : public HandoffSessionProxyHeaderTest,
      public ::testing::WithParamInterface<std::tuple<SocketAddrsTlvMode, ClientFdMismatchParam>> {
};

/**
 * Authentication relies on the addresses in the socket addresses TLV, so the handoff fails if the
 * client fd's peer or local address differs from them. The session is left disconnected, and its
 * endpoints are the ones from before the handoff.
 */
TEST_P(HandoffSessionAuthEnvironmentClientFdMismatchTest, HandoffFailsWhenClientFdMismatches) {
    const auto& [mode, param] = GetParam();
    unittest::ServerParameterGuard tlvMode{"proxyUnixSocketSocketAddrsTlvMode",
                                           std::string(toString(mode))};
    sendSocketAddrsProxyHeader(param.tlvValue);
    ASSERT_NO_THROW(session->prelude());
    const auto remoteBefore = session->remote();
    const auto localBefore = session->local();

    setPosixSocketAddrs(
        param.peerAddr, param.peerPort, param.localAddr, param.localPort, param.peerScopeId);
    const auto numFailedHandoffsBefore = getHandoffServerStatusMetric(HandoffOutcome::Failed);
    sendHandoffMessage();

    auto result = session->sourceMessage();
    ASSERT_EQ(result.getStatus().code(), ErrorCodes::ProtocolError);
    ASSERT_FALSE(session->isConnected());
    ASSERT_EQ(session->remote(), remoteBefore);
    ASSERT_EQ(session->local(), localBefore);
    ASSERT_EQ(getHandoffServerStatusMetric(HandoffOutcome::Failed), numFailedHandoffsBefore + 1);
}

INSTANTIATE_TEST_SUITE_P(
    ClientFdMismatches,
    HandoffSessionAuthEnvironmentClientFdMismatchTest,
    ::testing::Combine(
        ::testing::Values(kPrefer, kRequire),
        ::testing::Values(
            ClientFdMismatchParam{.name = "PeerAddr", .peerAddr = kSocketAddrsOtherPeerV4},
            ClientFdMismatchParam{.name = "PeerPort", .peerPort = kSocketAddrsPeerPort + 1},
            ClientFdMismatchParam{.name = "LocalAddr", .localAddr = kSocketAddrsOtherListenerV4},
            ClientFdMismatchParam{.name = "LocalPort", .localPort = kSocketAddrsListenerPort + 1},
            // The fd's peer is kSocketAddrsOtherPeerV6, and the TLV's is kSocketAddrsPeerV6.
            ClientFdMismatchParam{.name = "Ipv6PeerAddr",
                                  .tlvValue = makeTestIpv6SocketAddrsValue(),
                                  .peerAddr = kSocketAddrsOtherPeerV6,
                                  .localAddr = kSocketAddrsListenerV6},
            // The scope id only appears in the address of a link-local peer.
            ClientFdMismatchParam{
                .name = "Ipv6PeerScopeId",
                .tlvValue = makeLinkLocalIpv6SocketAddrsValue(kSocketAddrsPeerScopeId),
                .peerAddr = kSocketAddrsLinkLocalPeerV6,
                .localAddr = kSocketAddrsListenerV6,
                .peerScopeId = kSocketAddrsOtherPeerScopeId})),
    [](const ::testing::TestParamInfo<std::tuple<SocketAddrsTlvMode, ClientFdMismatchParam>>&
           info) {
        return capitalized(toString(std::get<0>(info.param))) + std::get<1>(info.param).name;
    });

/**
 * Exercises the complete session lifecycle in one continuous sequence: prelude() parses the PROXY
 * header, sourceMessage() returns a cleartext message, the handoff transitions the session to TLS,
 * and sourceMessage() returns a post-handoff TLS message. Verifies message content and session
 * state at each step.
 */
TEST_F(HandoffSessionProxyHeaderTest, FullSessionLifecycle) {
    // Pre-buffer the PROXY header and a cleartext ping so prelude() and the first
    // sourceMessage() complete synchronously on the main thread.
    auto header = buildProxyHeader(/*sniName=*/kTestSniName,
                                   /*subjectDN=*/nullptr,
                                   /*rolesBytes=*/nullptr,
                                   /*rolesLen=*/0);
    writeAll(proxyUdsFd, reinterpret_cast<const char*>(header.data()), header.size());

    BSONObj body1 = BSON("ping" << 1);
    BSONObj body2 = BSON("ping" << 2);

    Message msg1 = makeMessage(dbMsg, body1);
    writeAll(proxyUdsFd, msg1.buf(), msg1.size());

    auto validatePeerInfo = [&] {
        auto peerInfo = SSLPeerInfo::forSession(std::shared_ptr<transport::Session>(session));
        ASSERT_TRUE(peerInfo);
        ASSERT_EQ(peerInfo->sniName().value(), kTestSniName);
    };

    ASSERT_NO_THROW(session->prelude());
    ASSERT_EQ(session->getState_forTest(), HandoffSession::State::Cleartext);
    ASSERT_EQ(session->getSourceRemoteEndpoint().host(), kAddrBlockSrcV4);
    validatePeerInfo();

    auto result1 = session->sourceMessage();
    ASSERT_OK(result1.getStatus());
    ASSERT_BSONOBJ_EQ(BSONObj(result1.getValue().singleData().data()), body1);

    // Drive the handoff inline so the result for the message right after handoff is accessible
    // for content verification.
    serializeConnection();
    Message handoffMsg = buildSessionHandoffMessage(serializedState, extraCleartext);
    sendMessageWithFds(proxyUdsFd, handoffMsg, {proxyTlsFd});
    ::close(proxyTlsFd);
    proxyTlsFd = -1;

    StatusWith<Message> result2 = Status(ErrorCodes::InternalError, "not set");
    std::thread t([&] { result2 = session->sourceMessage(); });

    waitForSessionHandoff();
    clientSend(makeMessage(dbMsg, body2));
    t.join();

    ASSERT_OK(result2.getStatus());
    ASSERT_BSONOBJ_EQ(BSONObj(result2.getValue().singleData().data()), body2);
    ASSERT_EQ(session->getState_forTest(), HandoffSession::State::TLS);
    ASSERT_EQ(session->getSourceRemoteEndpoint().host(), kAddrBlockSrcV4);
    validatePeerInfo();
}

}  // namespace
}  // namespace mongo::transport
