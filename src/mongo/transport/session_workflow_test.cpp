// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/transport/session_workflow.h"

#include "mongo/base/checked_cast.h"
#include "mongo/base/data_range_cursor.h"
#include "mongo/base/data_type_endian.h"
#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/config.h"
#include "mongo/db/admission/egress_response_rate_limiter.h"
#include "mongo/db/admission/ingress_request_admission_context.h"
#include "mongo/db/admission/ingress_request_rate_limiter.h"
#include "mongo/db/admission/rate_limiter.h"
#include "mongo/db/auth/authorization_manager.h"
#include "mongo/db/baton.h"
#include "mongo/db/client.h"
#include "mongo/db/client_strand.h"
#include "mongo/db/commands/server_status/server_status.h"
#include "mongo/db/dbmessage.h"
#include "mongo/db/error_labels.h"
#include "mongo/db/error_labels_gen.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/service_context.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/logv2/log.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/platform/atomic.h"
#include "mongo/rpc/factory.h"
#include "mongo/rpc/get_status_from_command_result.h"
#include "mongo/rpc/legacy_reply.h"
#include "mongo/rpc/legacy_reply_builder.h"
#include "mongo/rpc/legacy_request.h"
#include "mongo/rpc/message.h"
#include "mongo/rpc/op_compressed.h"
#include "mongo/rpc/op_msg.h"
#include "mongo/rpc/op_msg_test.h"
#include "mongo/rpc/protocol.h"
#include "mongo/stdx/condition_variable.h"
#include "mongo/transport/asio/asio_session_manager.h"
#include "mongo/transport/message_compressor_base.h"
#include "mongo/transport/message_compressor_manager.h"
#include "mongo/transport/message_compressor_registry.h"
#include "mongo/transport/message_compressor_snappy.h"
#include "mongo/transport/service_entry_point.h"
#include "mongo/transport/service_executor.h"
#include "mongo/transport/session_establishment_rate_limiter.h"
#include "mongo/transport/session_manager_common.h"
#include "mongo/transport/session_manager_common_mock.h"
#include "mongo/transport/session_workflow_p.h"
#include "mongo/transport/session_workflow_test_util.h"
#include "mongo/transport/test_fixtures.h"
#include "mongo/transport/transport_layer_manager_impl.h"
#include "mongo/transport/transport_options_gen.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/log_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/concurrency/thread_pool.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/functional.h"
#include "mongo/util/future.h"
#include "mongo/util/future_impl.h"
#include "mongo/util/net/ssl_peer_info.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/shared_buffer.h"
#include "mongo/util/synchronized_value.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <iosfwd>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include <boost/move/utility_core.hpp>
#include <boost/smart_ptr.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>
#include <fmt/format.h>
// IWYU pragma: no_include "cxxabi.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo::transport {
namespace {
using namespace std::literals::string_view_literals;

using namespace admission;

const Status kClosedSessionError{ErrorCodes::SocketException, "Session is closed"};
const Status kNetworkError{ErrorCodes::HostUnreachable, "Someone is unreachable"};
const Status kShutdownError{ErrorCodes::ShutdownInProgress, "Something is shutting down"};
const Status kArbitraryError{ErrorCodes::InternalError, "Something happened"};

// Returns true iff `body` carries all of `expectedLabels` in its errorLabels array and no
// additional labels.
bool hasErrorLabels(const BSONObj& body, std::vector<std::string_view> expectedLabels) {
    if (!body.hasField(kErrorLabelsFieldName)) {
        return false;
    }
    auto labels = body[kErrorLabelsFieldName].Array();

    if (labels.size() != expectedLabels.size()) {
        return false;
    }

    return std::all_of(
        expectedLabels.begin(), expectedLabels.end(), [&](std::string_view expected) {
            return std::any_of(labels.begin(), labels.end(), [&](const BSONElement& e) {
                return e.String() == expected;
            });
        });
}

template <typename F>
struct FunctionTraits;
template <typename R, typename... A>
struct FunctionTraits<R(A...)> {
    using function_type = R(A...);
    using result_type = R;
    using tied_arguments_type = std::tuple<A&...>;
};

/** X-Macro defining the mocked event names and their function signatures */
#define EVENT_TABLE(X)                                                         \
    /* Session functions */                                                    \
    X(sessionWaitForData, Status())                                            \
    X(sessionSourceMessage, StatusWith<Message>())                             \
    X(sessionSinkMessage, Status(const Message&))                              \
    /* ServiceEntryPoint functions */                                          \
    X(sepHandleRequest, Future<DbResponse>(OperationContext*, const Message&)) \
    X(sepEndSession, void(const std::shared_ptr<Session>&))                    \
/**/

/**
 * Events generated by SessionWorkflow via virtual function calls to mock
 * objects. They are a means to observe and indirectly manipulate
 * SessionWorkflow's behavior to reproduce test scenarios.
 *
 * They are named for the mock object and function that emits them.
 */
#define X(e, sig) e,
enum class Event { EVENT_TABLE(X) };
#undef X

std::string_view toString(Event e) {
#define X(e, sig) #e ""sv,
    return std::array{EVENT_TABLE(X)}[static_cast<size_t>(e)];
#undef X
}

std::ostream& operator<<(std::ostream& os, Event e) {
    return os << toString(e);
}

/**
 * Trait that maps the Event enum to a function type.
 * Captures and analyzes the function type of each mocked Event.
 * We'll use these to enable type erasure in the framework.
 */
template <Event>
struct EventTraits;
#define X(e, sig) \
    template <>   \
    struct EventTraits<Event::e> : FunctionTraits<sig> {};
EVENT_TABLE(X)
#undef X

template <Event e>
using EventSigT = typename EventTraits<e>::function_type;
template <Event e>
using EventTiedArgumentsT = typename EventTraits<e>::tied_arguments_type;
template <Event e>
using EventResultT = typename EventTraits<e>::result_type;

Message makeOpMsg() {
    static auto nextId = Atomic<int>{0};
    auto omb = OpMsgBuilder{};
    omb.setBody(BSONObjBuilder{}.append("id", nextId.fetchAndAdd(1)).obj());
    return omb.finish();
}

DbResponse makeResponse(Message m) {
    DbResponse response{};
    response.response = m;
    return response;
}

DbResponse setExhaust(DbResponse response) {
    response.shouldRunAgainForExhaust = true;
    return response;
}

Message setExhaustSupported(Message msg) {
    OpMsg::setFlag(&msg, OpMsg::kExhaustSupported);
    return msg;
}

Message setMoreToCome(Message msg) {
    OpMsg::setFlag(&msg, OpMsg::kMoreToCome);
    return msg;
}

class MockExpectationSlot {
public:
    struct BasicExpectation {
        virtual ~BasicExpectation() = default;
        virtual Event event() const = 0;
    };

    template <Event e>
    struct Expectation : BasicExpectation {
        explicit Expectation(unique_function<EventSigT<e>> cb) : cb{std::move(cb)} {}
        Event event() const override {
            return e;
        }

        unique_function<EventSigT<e>> cb;
    };

    template <Event e>
    void push(unique_function<EventSigT<e>> cb) {
        std::lock_guard lk{_mutex};
        invariant(!_cb);
        _cb = std::make_unique<Expectation<e>>(std::move(cb));
        _cv.notify_one();
    }

    template <Event e>
    unique_function<EventSigT<e>> pop() {
        std::unique_lock lk{_mutex};
        _cv.wait(lk, [&] { return !!_cb; });
        auto h = std::exchange(_cb, {});
        invariant(h->event() == e,
                  fmt::format("Expecting {}, got {}", toString(h->event()), toString(e)));
        return std::move(static_cast<Expectation<e>&>(*h).cb);
    }

private:
    mutable std::mutex _mutex;
    stdx::condition_variable _cv;
    std::unique_ptr<BasicExpectation> _cb;
};

/**
 * Fixture that mocks interactions with a `SessionWorkflow`.
 */
class SessionWorkflowTest : public ServiceContextTest {
public:
    void setUp() override {
        ServiceContextTest::setUp();
        auto sc = getServiceContext();
        sc->getService()->setServiceEntryPoint(_makeServiceEntryPoint());
        ServiceExecutor::startupAll(sc);
        _initTransportLayer(sc);
        initializeNewSession();
        _threadPool->startup();
    }

    void tearDown() override {
        ScopeGuard guard = [&] {
            ServiceContextTest::tearDown();
        };
        getServiceContext()->getTransportLayerManager()->shutdown();
        _threadPool->shutdown();
        _threadPool->join();
        ServiceExecutor::shutdownAll(getServiceContext(), Seconds{10});
    }

    /**
     * This must be called before beginning a session workflow on a new session in the test. It
     * updates the _session shared pointer to a fresh session.
     */
    void initializeNewSession(HostAndPort remote = HostAndPort(),
                              SockAddr remoteAddr = SockAddr(),
                              SockAddr localAddr = SockAddr()) {
        _session = std::make_shared<CustomMockSession>(this, remote, remoteAddr, localAddr);
        _session->getTransportLayerCb = [this] {
            return _transportLayer;
        };
    }

    /** Waits for the current Session and SessionWorkflow to end. */
    void joinSessions() {
        ASSERT(sessionManager()->waitForNoSessions(Seconds{1}));
    }

    /** Launches a SessionWorkflow for the current session. */
    void startSession() {
        LOGV2(6742613, "Starting session");
        sessionManager()->startSession(_session);
    }

#ifdef MONGO_CONFIG_SSL
    /** Marks the current session as using TLS. Must be called before startSession(). */
    void markSessionAsTLS() {
        std::shared_ptr<Session> session = _session;
        SSLPeerInfo::forSession(session) = std::make_shared<SSLPeerInfo>(SSLX509Name{});
    }
#endif

    MockServiceEntryPoint* sep() {
        return checked_cast<MockServiceEntryPoint*>(
            getServiceContext()->getService()->getServiceEntryPoint());
    }

    virtual SessionManagerCommon* sessionManager() {
        return _sessionManager;
    }

    /**
     * Installs an arbitrary one-shot mock handler callback for the next event.
     * The next incoming mock event will invoke this callback and destroy it.
     */
    template <Event e>
    void injectMockResponse(unique_function<EventSigT<e>> cb) {
        _expect.push<e>(std::move(cb));
    }

    /**
     * Wrapper around `injectMockResponse`. Installs a handler for the `expected`
     * mock event, that will return the specified `result`.
     * Returns a `Future` that is fulfilled when that mock event occurs.
     */
    template <Event e>
    Future<void> asyncExpect(EventResultT<e> r) {
        auto pf = std::make_shared<PromiseAndFuture<void>>();
        injectMockResponse<e>([r = std::move(r), pf](auto&&...) mutable {
            pf->promise.emplaceValue();
            return std::move(r);
        });
        return std::move(pf->future);
    }

    template <Event e>
    Future<void> asyncExpect() {
        auto pf = std::make_shared<PromiseAndFuture<void>>();
        injectMockResponse<e>(
            [pf](const EventTiedArgumentsT<e>& args) mutable { pf->promise.emplaceValue(); });
        return std::move(pf->future);
    }

    // Overload that accepts a full callback. Blocks until the callback has returned, so any
    // captures are visible to the caller as soon as expect() returns.
    template <Event e>
    Future<void> asyncExpect(unique_function<EventSigT<e>> cb) {
        auto pf = std::make_shared<PromiseAndFuture<void>>();
        injectMockResponse<e>([cb = std::move(cb), pf](auto&&... args) mutable -> EventResultT<e> {
            if constexpr (std::is_void_v<EventResultT<e>>) {
                cb(std::forward<decltype(args)>(args)...);
                pf->promise.emplaceValue();
            } else {
                auto result = cb(std::forward<decltype(args)>(args)...);
                pf->promise.emplaceValue();
                return result;
            }
        });
        return std::move(pf->future);
    }

    template <Event e>
    void expect(EventResultT<e> r) {
        asyncExpect<e>(std::move(r)).get();
    }

    template <Event e>
    void expect() {
        asyncExpect<e>().get();
    }

    template <Event e>
    void expect(unique_function<EventSigT<e>> cb) {
        asyncExpect<e>(std::move(cb)).get();
    }

    /**
     * Installs a one-shot sepHandleRequest mock that runs `cb` with the OperationContext and
     * Message, then blocks until the mock fires. Using a synchronous wait ensures the
     * expectation slot is empty by the time the helper returns, so subsequent expect<>/inject
     * calls can safely push.
     */
    void runSepHandleRequest(unique_function<DbResponse(OperationContext*, const Message&)> cb) {
        auto pf = std::make_shared<PromiseAndFuture<void>>();
        injectMockResponse<Event::sepHandleRequest>(
            [cb = std::move(cb), pf](OperationContext* opCtx, const Message& msg) mutable {
                auto response = cb(opCtx, msg);
                pf->promise.emplaceValue();
                return response;
            });
        pf->future.get();
    }


    std::function<void(Client*)> onClientConnectCb;
    std::function<void(Client*)> onClientDisconnectCb;
    std::function<void()> onPreludeCb;

protected:
    class SWTObserver : public ClientTransportObserver {
    public:
        explicit SWTObserver(SessionWorkflowTest* test) : _test(test) {}
        void onClientConnect(Client* client) override {
            if (_test->onClientConnectCb)
                _test->onClientConnectCb(client);
        }
        void onClientDisconnect(Client* client) override {
            _test->_onMockEvent<Event::sepEndSession>(std::tie(client->session()));
            if (_test->onClientDisconnectCb) {
                _test->onClientDisconnectCb(client);
            }
        }

    private:
        SessionWorkflowTest* _test;
    };

    SessionManagerCommon* _sessionManager{nullptr};

private:
    class CustomMockSession : public CallbackMockSession {
    public:
        explicit CustomMockSession(SessionWorkflowTest* fixture,
                                   HostAndPort remote,
                                   SockAddr remoteAddr,
                                   SockAddr localAddr)
            : CallbackMockSession(remote, remoteAddr, localAddr) {
            endCb = [this] {
                *_connected = false;
            };
            isConnectedCb = [this] {
                return *_connected;
            };
            waitForDataCb = [fixture] {
                return fixture->_onMockEvent<Event::sessionWaitForData>(std::tie());
            };
            sourceMessageCb = [fixture] {
                return fixture->_onMockEvent<Event::sessionSourceMessage>(std::tie());
            };
            sinkMessageCb = [fixture](const Message& m) {
                return fixture->_onMockEvent<Event::sessionSinkMessage>(std::tie(m));
            };
            preludeCb = [fixture] {
                if (fixture->onPreludeCb)
                    fixture->onPreludeCb();
            };
            // The async variants will just run the same callback on `_threadPool`.
            auto async = [fixture](auto cb) {
                return ExecutorFuture<void>(fixture->_threadPool).then(cb).unsafeToInlineFuture();
            };
            asyncWaitForDataCb = [=, cb = waitForDataCb] {
                return async([cb] { return cb(); });
            };
            asyncSourceMessageCb = [=, cb = sourceMessageCb](const BatonHandle&) {
                return async([cb] { return cb(); });
            };
            asyncSinkMessageCb = [=, cb = sinkMessageCb](Message m, const BatonHandle&) {
                return async([cb, m = std::move(m)]() mutable { return cb(std::move(m)); });
            };
        }

    private:
        synchronized_value<bool> _connected{true};  // Born in the connected state.
    };

    std::shared_ptr<ThreadPool> _makeThreadPool() {
        ThreadPool::Options options{};
        options.poolName = "SessionWorkflowTest";
        return std::make_shared<ThreadPool>(std::move(options));
    }

    std::unique_ptr<MockServiceEntryPoint> _makeServiceEntryPoint() {
        auto sep = std::make_unique<MockServiceEntryPoint>();
        sep->handleRequestCb = [this](OperationContext* opCtx, const Message& msg) {
            return _onMockEvent<Event::sepHandleRequest>(std::tie(opCtx, msg));
        };
        return sep;
    }

    virtual std::unique_ptr<SessionManager> _initSessionManager(ServiceContext* svcCtx) {
        auto sm =
            std::make_unique<MockSessionManagerCommon>(svcCtx, std::make_unique<SWTObserver>(this));
        _sessionManager = sm.get();
        return sm;
    }

    void _initTransportLayer(ServiceContext* svcCtx) {
        auto tl =
            std::make_unique<test::TransportLayerMockWithReactor>(_initSessionManager(svcCtx));
        _transportLayer = tl.get();
        svcCtx->setTransportLayerManager(
            std::make_unique<TransportLayerManagerImpl>(std::move(tl)));

        auto tlm = svcCtx->getTransportLayerManager();
        invariant(tlm->setup());
        invariant(tlm->start());
    }

    /**
     * Called by all mock functions to notify the main thread and get a value with which to respond.
     * The mock function call is identified by an `event`.  If there isn't already an expectation,
     * the mock object will wait for one to be injected via a call to `injectMockResponse`.
     */
    template <Event event>
    EventResultT<event> _onMockEvent(const EventTiedArgumentsT<event>& args) {
        LOGV2_DEBUG(6742616, 2, "Mock event arrived", "event"_attr = toString(event));
        return std::apply(_expect.pop<event>(), args);
    }

    MockExpectationSlot _expect;
    std::shared_ptr<CustomMockSession> _session;
    std::shared_ptr<ThreadPool> _threadPool = _makeThreadPool();
    test::TransportLayerMockWithReactor* _transportLayer{nullptr};
};

/**
 * Verifies that `Session::prelude()` is invoked exactly once by `SessionWorkflow`, and that this
 * happens before any messages are sourced (read).
 */
TEST_F(SessionWorkflowTest, PreludeCalledExactlyOnceBeforeSourceMessage) {
    int preludeCount = 0;
    onPreludeCb = [&] {
        ++preludeCount;
    };

    startSession();

    // Once expect<sessionSourceMessage>() returns, the worker has already passed prelude(), so
    // preludeCount must be 1.
    expect<Event::sessionSourceMessage>(makeOpMsg());
    ASSERT_EQ(preludeCount, 1);
    expect<Event::sepHandleRequest>(makeResponse(makeOpMsg()));
    expect<Event::sessionSinkMessage>(Status::OK());

    // Second iteration: prelude() will not fire again.
    expect<Event::sessionSourceMessage>(makeOpMsg());
    expect<Event::sepHandleRequest>(makeResponse(makeOpMsg()));
    expect<Event::sessionSinkMessage>(Status::OK());

    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();

    ASSERT_EQ(preludeCount, 1);
}

TEST_F(SessionWorkflowTest, StartThenEndSession) {
    startSession();
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();
}

TEST_F(SessionWorkflowTest, OneNormalCommand) {
    startSession();
    expect<Event::sessionSourceMessage>(makeOpMsg());
    std::size_t activeOpsWhileHandling = 0;
    expect<Event::sepHandleRequest>([&](OperationContext*, const Message&) -> Future<DbResponse> {
        activeOpsWhileHandling = sessionManager()->getSessionStats().numActiveOperations;
        return makeResponse(makeOpMsg());
    });
    ASSERT_EQ(activeOpsWhileHandling, 1);
    expect<Event::sessionSinkMessage>(Status::OK());
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();
}

TEST_F(SessionWorkflowTest, IngressLogicalNetworkMetricsTest) {
    Message req = makeOpMsg();
    Message resp = []() {
        auto omb = OpMsgBuilder{};
        omb.setBody(BSONObjBuilder{}.append("ok", 1).append("msg", "command result").obj());
        return omb.finish();
    }();

    startSession();
    auto stats = test::NetworkConnectionStats::get(NetworkCounter::ConnectionType::kIngress);
    expect<Event::sessionSourceMessage>(req);
    expect<Event::sepHandleRequest>(makeResponse(resp));
    expect<Event::sessionSinkMessage>(Status::OK());
    auto diff = test::NetworkConnectionStats::get(NetworkCounter::ConnectionType::kIngress)
                    .getDifference(stats);
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();

    // Verify logical metrics of the ingress connection.
    ASSERT_EQ(diff.logicalBytesIn, req.size());
    ASSERT_EQ(diff.logicalBytesOut, resp.size());
    ASSERT_EQ(diff.numRequests, 1);
}

TEST_F(SessionWorkflowTest, OnClientDisconnectCalledOnCleanup) {
    otel::metrics::OtelMetricsCapturer capturer;
    int disconnects = 0;
    onClientDisconnectCb = [&](Client*) {
        ++disconnects;
    };
    startSession();
    ASSERT_EQ(disconnects, 0);
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();
    ASSERT_EQ(disconnects, 1);
    onClientDisconnectCb = nullptr;
}

/** Repro of one formerly troublesome scenario generated by the StepRunner test below. */
TEST_F(SessionWorkflowTest, MoreToComeDisconnectAtSource3) {
    startSession();
    // One more-to-come command, yields an empty response per wire protocol
    expect<Event::sessionSourceMessage>(setMoreToCome(makeOpMsg()));
    expect<Event::sepHandleRequest>(makeResponse({}));
    // Another message from session, this time a normal RPC.
    expect<Event::sessionSourceMessage>(makeOpMsg());
    expect<Event::sepHandleRequest>(makeResponse(makeOpMsg()));
    expect<Event::sessionSinkMessage>(Status::OK());
    // Client disconnects while we're waiting for their next command.
    expect<Event::sessionSourceMessage>(kShutdownError);
    expect<Event::sepEndSession>();
    joinSessions();
}

TEST_F(SessionWorkflowTest, GetOpenSession) {
    startSession();
    auto sessionIds = sessionManager()->getOpenSessionIDs();
    ASSERT_EQ(sessionIds.size(), 1);
    ASSERT_EQ(sessionManager()->getSessionStats().numOpenSessions, 1);
    ASSERT_EQ(sessionManager()->getSessionStats().numCreatedSessions, 1);
    expect<Event::sessionSourceMessage>(kShutdownError);
    expect<Event::sepEndSession>();
    joinSessions();
    ASSERT_EQ(sessionManager()->getSessionStats().numOpenSessions, 0);
    ASSERT_EQ(sessionManager()->getSessionStats().numCreatedSessions, 1);
}

/**
 * Check the behavior of an interrupted "getMore" exhaust command.
 * SessionWorkflow looks specifically for the "getMore" command name to trigger
 * this cleanup.
 */
TEST_F(SessionWorkflowTest, CleanupFromGetMore) {
    initializeNewSession();
    startSession();

    auto makeGetMoreRequest = [](int64_t cursorId) {
        OpMsgBuilder omb;
        omb.setBody(BSONObjBuilder{}
                        .append("getMore", cursorId)
                        .append("collection", "testColl")
                        .append("$db", "testDb")
                        .obj());
        return setExhaustSupported(omb.finish());
    };

    auto makeGetMoreResponse = [] {
        DbResponse response;
        OpMsgBuilder omb;
        omb.setBody(BSONObjBuilder{}.append("id", int64_t{0}).obj());
        response.response = omb.finish();
        return response;
    };

    // Produce the condition of having an active `getMore` exhaust command.
    expect<Event::sessionSourceMessage>(makeGetMoreRequest(123));
    expect<Event::sepHandleRequest>(setExhaust(makeGetMoreResponse()));

    expect<Event::sessionSinkMessage>(Status::OK());

    // Test thread waits on this to ensure the callback is run by the ServiceEntryPoint (and
    // therefore popped) before another callback is pushed.
    auto pf = std::make_shared<PromiseAndFuture<void>>();

    // Simulate a client disconnect during handleRequest. The cleanup of
    // exhaust resources happens when the session disconnects. After the simulated
    // client disconnect, expect the SessionWorkflow to issue a fire-and-forget "killCursors".
    injectMockResponse<Event::sepHandleRequest>(
        [promise = std::move(pf->promise)](OperationContext* opCtx, const Message& msg) mutable {
            promise.emplaceValue();
            // Simulate the opCtx being marked as killed due to client disconnect.
            opCtx->markKilled(ErrorCodes::ClientDisconnect);
            return Status(ErrorCodes::ClientDisconnect,
                          "ClientDisconnect as part of testing session cleanup.");
        });
    pf->future.get();

    PromiseAndFuture<Message> killCursors;
    injectMockResponse<Event::sepHandleRequest>(
        [p = std::move(killCursors.promise)](OperationContext*, const Message& msg) mutable {
            p.emplaceValue(msg);
            return makeResponse({});
        });
    ASSERT_EQ(OpMsgRequest::parse(killCursors.future.get()).getCommandName(), "killCursors"sv);

    // Because they're fire-and-forget commands, we will only observe `handleRequest`
    // calls to the SEP for the cleanup "killCursors", and the next thing to happen
    // will be the end of the session.
    expect<Event::sepEndSession>();
    joinSessions();
}

#ifdef MONGO_CONFIG_WIREDTIGER_ENABLED
class SessionWorkflowExhaustChecksumTest : public SessionWorkflowTest {
public:
    static void assertValidChecksum(const Message& m) {
        ASSERT_TRUE(OpMsg::isFlagSet(m, OpMsg::kChecksumPresent));
        ASSERT_EQ(
            OpMsg::getChecksum(m),
            wiredtiger_crc32c_func()(m.singleData().view2ptr(), m.size() - OpMsg::kCrc32Size));
        ASSERT_DOES_NOT_THROW(OpMsg::parse(m));
    }

    static Message copyMessage(const Message& m) {
        auto buffer = SharedBuffer::allocate(m.size());
        std::memcpy(buffer.get(), m.buf(), m.size());
        return Message{std::move(buffer)};
    }

    /** Reconstructs the old response-finalization order using the actual response IDs. */
    static void assertMatchesLegacyResponse(const Message& original,
                                            const Message& actual,
                                            bool requestHasChecksum,
                                            bool continueExhaust,
                                            bool moreToCome,
                                            bool tls) {
        auto expected = copyMessage(original);
        expected.header().setId(actual.header().getId());
        expected.header().setResponseToMsgId(actual.header().getResponseToMsgId());
        if (requestHasChecksum && !tls) {
            OpMsg::appendChecksum(&expected);
        }
        if (continueExhaust) {
            OpMsg::removeChecksum(&expected);
            if (moreToCome) {
                OpMsg::setFlag(&expected, OpMsg::kMoreToCome);
            }
            if (requestHasChecksum) {
                OpMsg::appendChecksum(&expected);
            }
        }
        ASSERT_EQ(expected.size(), actual.size());
        ASSERT_EQ(std::string_view(expected.buf(), expected.size()),
                  std::string_view(actual.buf(), actual.size()));
    }

    /**
     * Runs one exhaust continuation followed by a final batch and an ordinary request on the
     * same connection. 'nextInvocation', if set, is the body of the synthetic request.
     */
    void runExhaustIteration(bool requestHasChecksum,
                             bool expectMoreToCome,
                             boost::optional<BSONObj> nextInvocation = boost::none,
                             bool tls = false,
                             bool compressed = false) {
        auto request = setExhaustSupported(makeOpMsg());
        request.header().setId(nextMessageId());
        request.header().setResponseToMsgId(0);
        const auto requestBody = OpMsg::parse(request).body.getOwned();
        if (requestHasChecksum) {
            OpMsg::appendChecksum(&request);
        }
        const auto requestId = request.header().getId();

        auto firstResponse = setExhaust(makeResponse(makeOpMsg()));
        firstResponse.nextInvocation = nextInvocation;
        const auto originalFirstResponse = copyMessage(firstResponse.response);
        auto finalResponse = makeResponse(makeOpMsg());
        const auto originalFinalResponse = copyMessage(finalResponse.response);

        if (compressed) {
            _compressorRegistry.setSupportedCompressors({"snappy"});
            _compressorRegistry.registerImplementation(std::make_unique<SnappyMessageCompressor>());
            uassertStatusOK(_compressorRegistry.finalizeSupportedCompressors());
            onClientConnectCb = [this](Client* client) {
                MessageCompressorManager::forSession(client->session()) = MessageCompressorManager(
                    MessageCompressionDirection::kIngress, &_compressorRegistry);
            };
            const auto snappyId = static_cast<MessageCompressorId>(MessageCompressor::kSnappy);
            request = uassertStatusOK(_compressionManager.compressMessage(request, &snappyId));
        }

        startSession();
        expect<Event::sessionSourceMessage>(request);
        expect<Event::sepHandleRequest>(std::move(firstResponse));

        Message sunk;
        expect<Event::sessionSinkMessage>([&](const Message& m) {
            sunk = m;
            return Status::OK();
        });

        Message synthetic;
        expect<Event::sepHandleRequest>(
            [&](OperationContext*, const Message& m) -> Future<DbResponse> {
                synthetic = copyMessage(m);
                return std::move(finalResponse);
            });

        Message finalSunk;
        expect<Event::sessionSinkMessage>([&](const Message& m) {
            finalSunk = m;
            return Status::OK();
        });

        auto ordinaryRequest = makeOpMsg();
        ordinaryRequest.header().setId(nextMessageId());
        ordinaryRequest.header().setResponseToMsgId(0);
        const auto ordinaryRequestId = ordinaryRequest.header().getId();
        expect<Event::sessionSourceMessage>(ordinaryRequest);
        expect<Event::sepHandleRequest>(makeResponse(makeOpMsg()));
        Message ordinarySunk;
        expect<Event::sessionSinkMessage>([&](const Message& m) {
            ordinarySunk = m;
            return Status::OK();
        });
        expect<Event::sessionSourceMessage>(kClosedSessionError);
        expect<Event::sepEndSession>();
        joinSessions();
        onClientConnectCb = nullptr;

        if (compressed) {
            ASSERT_EQ(sunk.operation(), dbCompressed);
            ASSERT_EQ(finalSunk.operation(), dbCompressed);
            sunk = uassertStatusOK(_compressionManager.decompressMessage(sunk));
            finalSunk = uassertStatusOK(_compressionManager.decompressMessage(finalSunk));
        }

        ASSERT_EQ(sunk.header().getResponseToMsgId(), requestId);
        ASSERT_EQ(OpMsg::isFlagSet(sunk, OpMsg::kMoreToCome), expectMoreToCome);
        ASSERT_EQ(OpMsg::isFlagSet(sunk, OpMsg::kChecksumPresent), requestHasChecksum);
        if (requestHasChecksum) {
            assertValidChecksum(sunk);
        }
        ASSERT_DOES_NOT_THROW(OpMsg::parse(sunk));
        assertMatchesLegacyResponse(originalFirstResponse,
                                    sunk,
                                    requestHasChecksum,
                                    true /* continueExhaust */,
                                    expectMoreToCome,
                                    tls);

        ASSERT_TRUE(OpMsg::isFlagSet(synthetic, OpMsg::kExhaustSupported));
        ASSERT_EQ(OpMsg::isFlagSet(synthetic, OpMsg::kChecksumPresent), requestHasChecksum);
        ASSERT_EQ(synthetic.header().getId(), sunk.header().getId());
        ASSERT_EQ(synthetic.header().getResponseToMsgId(), requestId);
        if (requestHasChecksum) {
            assertValidChecksum(synthetic);
        }
        ASSERT_BSONOBJ_EQ(OpMsg::parse(synthetic).body,
                          nextInvocation ? *nextInvocation : requestBody);

        // The final batch ends the stream: no moreToCome. It is an ordinary response, so it is
        // checksummed when requested, except over TLS.
        const bool finalHasChecksum = requestHasChecksum && !tls;
        ASSERT_EQ(finalSunk.header().getResponseToMsgId(), synthetic.header().getId());
        ASSERT_FALSE(OpMsg::isFlagSet(finalSunk, OpMsg::kMoreToCome));
        ASSERT_EQ(OpMsg::isFlagSet(finalSunk, OpMsg::kChecksumPresent), finalHasChecksum);
        if (finalHasChecksum) {
            assertValidChecksum(finalSunk);
        }
        ASSERT_DOES_NOT_THROW(OpMsg::parse(finalSunk));
        assertMatchesLegacyResponse(originalFinalResponse,
                                    finalSunk,
                                    requestHasChecksum,
                                    false /* continueExhaust */,
                                    false /* moreToCome */,
                                    tls);

        ASSERT_EQ(ordinarySunk.operation(), dbMsg);
        ASSERT_EQ(ordinarySunk.header().getResponseToMsgId(), ordinaryRequestId);
        ASSERT_FALSE(OpMsg::isFlagSet(ordinarySunk, OpMsg::kMoreToCome));
        ASSERT_FALSE(OpMsg::isFlagSet(ordinarySunk, OpMsg::kChecksumPresent));
        ASSERT_DOES_NOT_THROW(OpMsg::parse(ordinarySunk));
    }

private:
    MessageCompressorRegistry _compressorRegistry;
    MessageCompressorManager _compressionManager{MessageCompressionDirection::kEgress,
                                                 &_compressorRegistry};
};

TEST_F(SessionWorkflowExhaustChecksumTest, ExhaustResponseChecksumCoversMoreToCome) {
    runExhaustIteration(true /* requestHasChecksum */, true /* expectMoreToCome */);
}

TEST_F(SessionWorkflowExhaustChecksumTest, ExhaustResponseWithoutChecksum) {
    runExhaustIteration(false /* requestHasChecksum */, true /* expectMoreToCome */);
}

TEST_F(SessionWorkflowExhaustChecksumTest, ExhaustResponseChecksumWithoutMoreToCome) {
    FailPointEnableBlock fp("doNotSetMoreToCome");
    runExhaustIteration(true /* requestHasChecksum */, false /* expectMoreToCome */);
}

TEST_F(SessionWorkflowExhaustChecksumTest, ExhaustNextInvocationChecksum) {
    runExhaustIteration(true /* requestHasChecksum */,
                        true /* expectMoreToCome */,
                        BSON("next" << 1 << "$db"
                                    << "test"));
}

TEST_F(SessionWorkflowExhaustChecksumTest, CompressedExhaustResponseChecksum) {
    runExhaustIteration(true /* requestHasChecksum */,
                        true /* expectMoreToCome */,
                        boost::none,
                        false /* tls */,
                        true /* compressed */);
}

TEST_F(SessionWorkflowExhaustChecksumTest, CompressedExhaustResponseWithoutChecksum) {
    runExhaustIteration(false /* requestHasChecksum */,
                        true /* expectMoreToCome */,
                        boost::none,
                        false /* tls */,
                        true /* compressed */);
}

TEST_F(SessionWorkflowExhaustChecksumTest, CompressedExhaustNextInvocationChecksum) {
    runExhaustIteration(true /* requestHasChecksum */,
                        true /* expectMoreToCome */,
                        BSON("next" << 1 << "$db" << "test"),
                        false /* tls */,
                        true /* compressed */);
}

TEST_F(SessionWorkflowExhaustChecksumTest, ExhaustContinuationRequiresClientSupport) {
    auto request = makeOpMsg();
    request.header().setId(nextMessageId());
    request.header().setResponseToMsgId(0);
    OpMsg::appendChecksum(&request);
    const auto requestId = request.header().getId();
    auto response = setExhaust(makeResponse(makeOpMsg()));
    const auto originalResponse = copyMessage(response.response);

    startSession();
    expect<Event::sessionSourceMessage>(request);
    expect<Event::sepHandleRequest>(std::move(response));
    Message sunk;
    expect<Event::sessionSinkMessage>([&](const Message& m) {
        sunk = m;
        return Status::OK();
    });
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();

    ASSERT_EQ(sunk.header().getResponseToMsgId(), requestId);
    ASSERT_FALSE(OpMsg::isFlagSet(sunk, OpMsg::kMoreToCome));
    assertValidChecksum(sunk);
    assertMatchesLegacyResponse(originalResponse,
                                sunk,
                                true /* requestHasChecksum */,
                                false /* continueExhaust */,
                                false /* moreToCome */,
                                false /* tls */);
}

TEST_F(SessionWorkflowExhaustChecksumTest, OrdinaryResponseChecksum) {
    auto request = makeOpMsg();
    request.header().setId(nextMessageId());
    request.header().setResponseToMsgId(0);
    OpMsg::appendChecksum(&request);
    const auto requestId = request.header().getId();

    startSession();
    expect<Event::sessionSourceMessage>(request);
    expect<Event::sepHandleRequest>(makeResponse(makeOpMsg()));
    Message sunk;
    expect<Event::sessionSinkMessage>([&](const Message& m) {
        sunk = m;
        return Status::OK();
    });
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();

    ASSERT_EQ(sunk.header().getResponseToMsgId(), requestId);
    ASSERT_FALSE(OpMsg::isFlagSet(sunk, OpMsg::kMoreToCome));
    assertValidChecksum(sunk);
}

#ifdef MONGO_CONFIG_SSL
TEST_F(SessionWorkflowExhaustChecksumTest, TLSOrdinaryResponseHasNoChecksum) {
    auto request = makeOpMsg();
    request.header().setId(nextMessageId());
    request.header().setResponseToMsgId(0);
    OpMsg::appendChecksum(&request);

    markSessionAsTLS();
    startSession();
    expect<Event::sessionSourceMessage>(request);
    expect<Event::sepHandleRequest>(makeResponse(makeOpMsg()));
    Message sunk;
    expect<Event::sessionSinkMessage>([&](const Message& m) {
        sunk = m;
        return Status::OK();
    });
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();

    ASSERT_FALSE(OpMsg::isFlagSet(sunk, OpMsg::kChecksumPresent));
}

TEST_F(SessionWorkflowExhaustChecksumTest, TLSExhaustResponseKeepsChecksum) {
    markSessionAsTLS();
    runExhaustIteration(
        true /* requestHasChecksum */, true /* expectMoreToCome */, boost::none, true /* tls */);
}

TEST_F(SessionWorkflowExhaustChecksumTest, TLSCompressedExhaustResponseKeepsChecksum) {
    markSessionAsTLS();
    runExhaustIteration(true /* requestHasChecksum */,
                        true /* expectMoreToCome */,
                        boost::none,
                        true /* tls */,
                        true /* compressed */);
}

TEST_F(SessionWorkflowExhaustChecksumTest, TLSExhaustResponseWithoutChecksum) {
    markSessionAsTLS();
    runExhaustIteration(
        false /* requestHasChecksum */, true /* expectMoreToCome */, boost::none, true /* tls */);
}
#endif  // MONGO_CONFIG_SSL
#endif  // MONGO_CONFIG_WIREDTIGER_ENABLED

class ConnectionEstablishmentQueueingTest : public SessionWorkflowTest {
public:
    AsioSessionManager* sessionManager() override {
        return dynamic_cast<AsioSessionManager*>(_sessionManager);
    }

    BSONObj getConnectionStats() {
        auto client = getServiceContext()->getService()->makeClient("getConnectionStats");
        auto opCtx = client->makeOperationContext();
        auto stats = _connectionsSection->generateSection(opCtx.get(), BSONElement{});
        LOGV2(10481100, "Connection stats", "stats"_attr = stats);
        return stats;
    }

    // The rate parameter can't go below 1/sec, so set the limiter directly. Powers of two keep the
    // burst size at exactly one token.
    void useSingleTokenThatNeverRefills() {
        constexpr double kRefillSecs = 1 << 30;
        sessionManager()->getSessionEstablishmentRateLimiter().updateRateParameters(
            /*refreshRatePerSec=*/1 / kRefillSecs, /*burstCapacitySecs=*/kRefillSecs);
    }

    void waitUntil(std::function<bool()> pred) {
        const auto deadline = Date_t::now() + Minutes{2};
        while (!pred()) {
            ASSERT_LT(Date_t::now(), deadline) << "waitUntil timed out";
            sleepmillis(10);
        }
    }

private:
    std::unique_ptr<SessionManager> _initSessionManager(ServiceContext* svcCtx) override {
        auto sm = std::make_unique<AsioSessionManager>(svcCtx, std::make_unique<SWTObserver>(this));
        _sessionManager = sm.get();
        return sm;
    }

    ServerStatusSection* _connectionsSection = [] {
        for (auto it = ServerStatusSectionRegistry::instance()->begin();
             it != ServerStatusSectionRegistry::instance()->end();
             ++it) {
            if (it->second->getSectionName() == "connections")
                return it->second.get();
        }
        MONGO_UNREACHABLE;
    }();

    unittest::ServerParameterGuard featureEnabled{
        "ingressConnectionEstablishmentRateLimiterEnabled", true};
    unittest::MinimumLoggedSeverityGuard logSeverityGuard{logv2::LogComponent::kDefault,
                                                          logv2::LogSeverity::Debug(4)};
};

TEST_F(ConnectionEstablishmentQueueingTest, RejectEstablishmentWhenQueueingDisabled) {
    useSingleTokenThatNeverRefills();

    // The first session gets a token successfully and calls sourceMessage.
    startSession();
    expect<Event::sessionSourceMessage>(makeOpMsg());
    waitUntil([&] { return getConnectionStats()["active"].numberLong() == 1; });
    ASSERT_EQ(getConnectionStats()["active"].numberLong(), 1);
    ASSERT_EQ(getConnectionStats()["current"].numberLong(), 1);
    expect<Event::sepHandleRequest>(makeResponse(makeOpMsg()));
    expect<Event::sessionSinkMessage>(Status::OK());
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();

    // The next session fails to get a token and is closed because queueing is disabled.
    initializeNewSession();
    startSession();
    expect<Event::sepEndSession>();

    // Rejected connections should be counted in both server status sections.
    ASSERT_EQ(getConnectionStats()["rejected"].numberLong(), 1);
    ASSERT_EQ(getConnectionStats()["establishmentRateLimit"]["rejected"].numberLong(), 1);
    ASSERT_EQ(getConnectionStats()["queuedForEstablishment"].numberLong(), 0);
    ASSERT_EQ(getConnectionStats()["totalCreated"].numberLong(), 2);
    ASSERT_EQ(sessionManager()->getSessionStats().numRejectedSessions, 1);
    ASSERT_EQ(sessionManager()->getSessionEstablishmentRateLimiter().rejected(), 1);

    joinSessions();
}

TEST_F(ConnectionEstablishmentQueueingTest, InterruptQueuedEstablishments) {
    unittest::ServerParameterGuard maxQueueDepth{"ingressConnectionEstablishmentMaxQueueDepth", 10};
    const auto initialAvailable = getConnectionStats()["available"].numberLong();

    // The first session gets a token successfully and calls sourceMessage.
    startSession();
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();

    // Configure the failpoint to make the next session fail to get a token and stay queued until it
    // is interrupted.
    FailPointEnableBlock hangInRateLimiterFp(
        "hangInRateLimiter",
        BSON("limiter" << transport::SessionEstablishmentRateLimiter::kRateLimiterName));

    initializeNewSession();
    startSession();

    // Ensure the session queues.
    waitUntil([&] { return getConnectionStats()["queuedForEstablishment"].numberLong() == 1; });
    // Queued connections should be counted in "queuedForEstablishment", "totalCreated", and
    // "available" stats.
    ASSERT_EQ(getConnectionStats()["queuedForEstablishment"].numberLong(), 1);
    ASSERT_EQ(sessionManager()->getSessionEstablishmentRateLimiter().queued(), 1);
    ASSERT_EQ(getConnectionStats()["available"].numberLong(), initialAvailable - 1);
    ASSERT_EQ(getConnectionStats()["totalCreated"].numberLong(), 2);

    // Queued connections shouldn't be counted as active or current.
    ASSERT_EQ(getConnectionStats()["active"].numberLong(), 0);
    ASSERT_EQ(getConnectionStats()["current"].numberLong(), 0);

    getServiceContext()->setKillAllOperations();
    expect<Event::sepEndSession>();

    ASSERT_EQ(getConnectionStats()["queuedForEstablishment"].numberLong(), 0);

    joinSessions();
}

TEST_F(ConnectionEstablishmentQueueingTest, BypassQueueingEstablishment) {
    std::string ip = "127.0.0.1";
    unittest::ServerParameterGuard exemptionsGuard(
        "ingressConnectionEstablishmentRateLimiterBypass",
        BSON("ranges" << BSONArray(BSON("0" << ip))));
    useSingleTokenThatNeverRefills();

    // The first session gets a token successfully and calls sourceMessage.
    startSession();
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();

    // Non-exempt ips fail because there are no tokens available and queueing is disabled.
    initializeNewSession(HostAndPort("192.168.0.53", 27017),
                         SockAddr::create("192.168.0.53", 27017, AF_INET));
    startSession();
    expect<Event::sepEndSession>();
    ASSERT_EQ(getConnectionStats()["establishmentRateLimit"]["rejected"].numberLong(), 1);

    // Exempted ips get through.
    initializeNewSession(HostAndPort(ip, 27017), SockAddr::create(ip, 27017, AF_INET));
    startSession();
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    ASSERT_EQ(getConnectionStats()["establishmentRateLimit"]["exempted"].numberLong(), 1);
    ASSERT_EQ(sessionManager()->getSessionEstablishmentRateLimiter().exempted(), 1);

    joinSessions();
}

/**
 * Verifies that rateLimitInterrupted is incremented when a queued session's client disconnects.
 */
TEST_F(ConnectionEstablishmentQueueingTest, RateLimitInterruptedOnClientDisconnect) {
    unittest::ServerParameterGuard maxQueueDepth{"ingressConnectionEstablishmentMaxQueueDepth", 10};

    // First session consumes the burst token.
    startSession();
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();

    // Configure the failpoint to make the next session fail to get a token and stay queued until
    // it disconnects.
    FailPointEnableBlock hangInLimiterFp(
        "hangInRateLimiter",
        BSON("limiter" << transport::SessionEstablishmentRateLimiter::kRateLimiterName));

    // Capture the second session's client when it connects.
    Client* queuedClient = nullptr;
    onClientConnectCb = [&](Client* client) {
        queuedClient = client;
    };

    // Second session queues waiting for a token.
    initializeNewSession();
    startSession();
    onClientConnectCb = nullptr;

    // Wait for the session to queue and for the establishment opCtx to be created.
    ASSERT_NE(queuedClient, nullptr);
    waitUntil([&] { return sessionManager()->getSessionEstablishmentRateLimiter().queued() == 1; });

    // Simulate client disconnect by killing the establishment opCtx with ClientDisconnect.
    {
        ClientLock clientLock(queuedClient);
        if (auto* opCtx = queuedClient->getOperationContext()) {
            getServiceContext()->killOperation(clientLock, opCtx, ErrorCodes::ClientDisconnect);
        }
    }

    expect<Event::sepEndSession>();
    joinSessions();

    ASSERT_EQ(
        sessionManager()->getSessionEstablishmentRateLimiter().interruptedDueToClientDisconnect(),
        1);
}

/**
 * Verifies that `Session::prelude()` is invoked before the session establishment rate limiter is
 * consulted.
 */
TEST_F(ConnectionEstablishmentQueueingTest, PreludeCalledBeforeConnectionEstablishmentRateLimiter) {
    useSingleTokenThatNeverRefills();

    // The first session consumes the burst token and completes.
    startSession();
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();

    // Second session: burst is exhausted and queueing is disabled, so the connection establishment
    // rate limiter will reject it. Verify that `Session::prelude()` was called anyway (before the
    // rate limiter rejected the session).
    bool preludeFired = false;
    onPreludeCb = [&] {
        preludeFired = true;
    };
    initializeNewSession();
    startSession();

    // Because the rate limiter rejected the session, it is now ended.
    expect<Event::sepEndSession>();
    joinSessions();

    ASSERT_TRUE(preludeFired);
}

class IngressRequestRateLimiterTest : public SessionWorkflowTest {
public:
    struct IngressRequestRateLimiterStats {
        std::int32_t rejectedAdmissions;
        std::int32_t successfulAdmissions;
        std::int32_t exemptedAdmissions;
        std::int32_t attemptedAdmissions;
        std::int32_t addedToQueue;
        std::int32_t removedFromQueue;
        double totalAvailableTokens;
    };

    void setUp() override {
        SessionWorkflowTest::setUp();
        auto& registry = MessageCompressorRegistry::get();
        const auto& compressorNames = registry.getCompressorNames();

        if (std::ranges::find(compressorNames, "snappy") == compressorNames.end()) {
            registry.setSupportedCompressors({"snappy"});
            registry.registerImplementation(std::make_unique<SnappyMessageCompressor>());
            uassertStatusOK(registry.finalizeSupportedCompressors());
        }

        _requestLimiterEnabled.emplace("ingressRequestRateLimiterEnabled", true);

        // The rate limiter's admission counters are backed by process-global OTel instruments.
        // Snapshot the counters now so each test can assert on the delta it
        // produced rather than on absolute, leak-prone values.
        _baselineStats = getRateLimiterStats();
        _baselineEgressAttemptedAdmissions = getEgressAttemptedAdmissions();
    }

    auto enableRateOverrideBehaviorWithSpecifiedBurstSize(double burstSize) -> void {
        _overrideFailpoint.emplace("ingressRequestRateLimiterFractionalRateOverride",
                                   BSON("rate" << kVerySlowRate));
        _requestLimiterBurstCapacitySecs.emplace(
            "ingressRequestAdmissionBurstCapacitySecs",
            _convertBurstSizeToBurstCapacitySecs(kVerySlowRate, burstSize));
    }

    auto getRateLimiterStats() -> IngressRequestRateLimiterStats {
        const auto sc = getServiceContext();
        BSONObjBuilder bob;
        IngressRequestRateLimiter::get(sc).appendStats(&bob);
        auto stats = bob.obj();
        LOGV2(10638801, "Request rate limiter stats", "stats"_attr = stats);
        return IngressRequestRateLimiterStats{
            .rejectedAdmissions = stats["rejectedAdmissions"].numberInt(),
            .successfulAdmissions = stats["successfulAdmissions"].numberInt(),
            .exemptedAdmissions = stats["exemptedAdmissions"].numberInt(),
            .attemptedAdmissions = stats["attemptedAdmissions"].numberInt(),
            .addedToQueue = stats["addedToQueue"].numberInt(),
            .removedFromQueue = stats["removedFromQueue"].numberInt(),
            .totalAvailableTokens = stats["totalAvailableTokens"].numberDouble(),
        };
    }

    auto getRateLimiterStatsDelta() -> IngressRequestRateLimiterStats {
        const auto current = getRateLimiterStats();
        return IngressRequestRateLimiterStats{
            .rejectedAdmissions = current.rejectedAdmissions - _baselineStats.rejectedAdmissions,
            .successfulAdmissions =
                current.successfulAdmissions - _baselineStats.successfulAdmissions,
            .exemptedAdmissions = current.exemptedAdmissions - _baselineStats.exemptedAdmissions,
            .attemptedAdmissions = current.attemptedAdmissions - _baselineStats.attemptedAdmissions,
            .addedToQueue = current.addedToQueue - _baselineStats.addedToQueue,
            .removedFromQueue = current.removedFromQueue - _baselineStats.removedFromQueue,
            .totalAvailableTokens = current.totalAvailableTokens,
        };
    }

    auto compressMessage(Message message) -> Message {
        MessageCompressorManager compressorManager(MessageCompressionDirection::kUncounted);
        const auto cid = static_cast<MessageCompressorId>(MessageCompressor::kSnappy);
        return uassertStatusOK(compressorManager.compressMessage(message, &cid));
    }

    auto getEgressAttemptedAdmissions() -> int64_t {
        return EgressResponseRateLimiter::get(getServiceContext()).stats().attemptedAdmissions();
    }

    auto getEgressAttemptedAdmissionsDelta() -> int64_t {
        return getEgressAttemptedAdmissions() - _baselineEgressAttemptedAdmissions;
    }

    /**
     * Drives one fire-and-forget request to consume the burst, then a second request that the
     * ingress limiter rejects, sinking the rejection reply through the egress path. Returns the
     * body of the sunk reply.
     */
    auto sinkOneRejectionReply() -> BSONObj {
        startSession();

        expect<Event::sessionSourceMessage>(setMoreToCome(makeOpMsg()));
        runSepHandleRequest(
            [](OperationContext*, const Message&) { return makeResponse(Message{}); });

        expect<Event::sessionSourceMessage>(makeOpMsg());
        BSONObj body;
        expect<Event::sessionSinkMessage>([&](const Message& m) {
            body = OpMsg::parse(m).body.getOwned();
            return Status::OK();
        });

        expect<Event::sessionSourceMessage>(kClosedSessionError);
        expect<Event::sepEndSession>();
        joinSessions();

        return body;
    }

private:
    double _convertBurstSizeToBurstCapacitySecs(double refreshRate, double burstSize) {
        // Rounding needed to ensure that the conversion back to burstSize won't be incorrect
        // due to imprecisions in floating point division.
        return std::round(burstSize / refreshRate);
    }

    static constexpr double kVerySlowRate = 5e-6;

    unittest::MinimumLoggedSeverityGuard _logSeverityGuard{logv2::LogComponent::kDefault,
                                                           logv2::LogSeverity::Debug(4)};

    boost::optional<FailPointEnableBlock> _overrideFailpoint;
    boost::optional<unittest::ServerParameterGuard> _requestLimiterEnabled;
    boost::optional<unittest::ServerParameterGuard> _requestLimiterBurstCapacitySecs;
    boost::optional<unittest::ServerParameterGuard> _requestAdmissionRatePerSec;
    IngressRequestRateLimiterStats _baselineStats{};
    int64_t _baselineEgressAttemptedAdmissions{0};
};

TEST_F(IngressRequestRateLimiterTest, FireAndForgetResponse) {
    enableRateOverrideBehaviorWithSpecifiedBurstSize(1.0);

    startSession();
    auto msg = makeOpMsg();
    setMoreToCome(msg);
    expect<Event::sessionSourceMessage>(msg);
    expect<Event::sepHandleRequest>(makeResponse(Message{}));
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();

    initializeNewSession();
    startSession();
    expect<Event::sessionSourceMessage>(msg);
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();

    joinSessions();

    const auto stats = getRateLimiterStatsDelta();

    ASSERT_EQ(stats.rejectedAdmissions, 1);
    ASSERT_EQ(stats.successfulAdmissions, 1);
    ASSERT_EQ(stats.exemptedAdmissions, 0);
    ASSERT_EQ(stats.attemptedAdmissions, 2);
    ASSERT_LT(stats.totalAvailableTokens, 1);
}

TEST_F(IngressRequestRateLimiterTest, FireAndForgetResponseCompressed) {
    enableRateOverrideBehaviorWithSpecifiedBurstSize(1.0);

    startSession();
    auto msg = makeOpMsg();
    setMoreToCome(msg);
    msg = compressMessage(msg);
    expect<Event::sessionSourceMessage>(msg);
    expect<Event::sepHandleRequest>(makeResponse(Message{}));
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();

    initializeNewSession();
    startSession();
    expect<Event::sessionSourceMessage>(msg);
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();

    joinSessions();

    const auto stats = getRateLimiterStatsDelta();

    ASSERT_EQ(stats.rejectedAdmissions, 1);
    ASSERT_EQ(stats.successfulAdmissions, 1);
    ASSERT_EQ(stats.exemptedAdmissions, 0);
    ASSERT_EQ(stats.attemptedAdmissions, 2);
    ASSERT_LT(stats.totalAvailableTokens, 1);
}

// Verifies that SessionWorkflow both sets the deferred admission token on the client and clears it
// via IterationFrame's destructor at the end of each iteration.
TEST_F(IngressRequestRateLimiterTest, IterationFrameClearsDeferredAdmissionTokenBetweenIterations) {
    enableRateOverrideBehaviorWithSpecifiedBurstSize(1.0);

    // Allow queueing so the post-burst request waits in the limiter rather than being rejected.
    unittest::ServerParameterGuard queueDepth{"ingressRequestAdmissionMaxQueueDepth", 4};

    startSession();

    // Iteration 1: burst is available; SessionWorkflow's _rateLimit grants a ready token via
    // admitRequest and stores it on the client.
    expect<Event::sessionSourceMessage>(setMoreToCome(makeOpMsg()));
    runSepHandleRequest([](OperationContext* opCtx, const Message&) {
        ASSERT_TRUE(
            IngressRequestRateLimiter::hasDeferredAdmissionToken_forTest(opCtx->getClient()));
        return makeResponse(Message{});
    });

    // Iteration 2: burst is exhausted; admitRequest queues and stores the resulting deferred
    // token on the client. The handler observes the token, and IterationFrame's destructor must
    // clear it when the iteration ends.
    expect<Event::sessionSourceMessage>(setMoreToCome(makeOpMsg()));
    runSepHandleRequest([](OperationContext* opCtx, const Message&) {
        ASSERT_TRUE(
            IngressRequestRateLimiter::hasDeferredAdmissionToken_forTest(opCtx->getClient()));
        return makeResponse(Message{});
    });

    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();

    // Iter 1 took the burst (success). Iter 2 added one to the queue. Neither token was consumed,
    // so each IterationFrame destructor cleared it, releasing iter 2's queue slot.
    const auto stats = getRateLimiterStatsDelta();
    ASSERT_EQ(stats.attemptedAdmissions, 2);
    ASSERT_EQ(stats.successfulAdmissions, 1);
    ASSERT_EQ(stats.rejectedAdmissions, 0);
    ASSERT_EQ(stats.addedToQueue, 1);
    ASSERT_EQ(stats.removedFromQueue, 1);
}

TEST_F(IngressRequestRateLimiterTest, ImmediateAdmissionIsRecordedInAdmissionContext) {
    enableRateOverrideBehaviorWithSpecifiedBurstSize(1.0);

    startSession();
    expect<Event::sessionSourceMessage>(setMoreToCome(makeOpMsg()));
    runSepHandleRequest([](OperationContext* opCtx, const Message&) {
        ASSERT_OK(IngressRequestRateLimiter::waitForAdmission(opCtx));
        ASSERT_FALSE(
            IngressRequestRateLimiter::hasDeferredAdmissionToken_forTest(opCtx->getClient()));
        auto& admCtx = IngressRequestAdmissionContext::get(opCtx);
        ASSERT_EQ(admCtx.getAdmissions(), 1);
        ASSERT_EQ(admCtx.totalTimeQueuedMicros(), Microseconds{0});
        return makeResponse(Message{});
    });
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();

    const auto stats = getRateLimiterStatsDelta();
    ASSERT_EQ(stats.successfulAdmissions, 1);
    ASSERT_EQ(stats.addedToQueue, 0);
}

TEST_F(IngressRequestRateLimiterTest, ImmediateAdmissionSurvivesLimiterDisabledBeforeWait) {
    enableRateOverrideBehaviorWithSpecifiedBurstSize(1.0);

    startSession();
    expect<Event::sessionSourceMessage>(setMoreToCome(makeOpMsg()));
    runSepHandleRequest([](OperationContext* opCtx, const Message&) {
        unittest::ServerParameterGuard disabled{"ingressRequestRateLimiterEnabled", false};
        ASSERT_OK(IngressRequestRateLimiter::waitForAdmission(opCtx));
        ASSERT_FALSE(
            IngressRequestRateLimiter::hasDeferredAdmissionToken_forTest(opCtx->getClient()));
        auto& admCtx = IngressRequestAdmissionContext::get(opCtx);
        ASSERT_EQ(admCtx.getAdmissions(), 1);
        ASSERT_EQ(admCtx.totalTimeQueuedMicros(), Microseconds{0});
        return makeResponse(Message{});
    });
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();

    const auto stats = getRateLimiterStatsDelta();
    ASSERT_EQ(stats.successfulAdmissions, 1);
    ASSERT_EQ(stats.exemptedAdmissions, 0);
}

TEST_F(IngressRequestRateLimiterTest, ImmediateRejectionHasExpectedErrorLabels) {
    enableRateOverrideBehaviorWithSpecifiedBurstSize(1.0);
    // Default maxQueueDepth is 0: requests are rejected immediately when the burst is
    // exhausted.

    startSession();

    // Iteration 1: burst is available; consume it with a fire-and-forget request.
    expect<Event::sessionSourceMessage>(setMoreToCome(makeOpMsg()));
    runSepHandleRequest([](OperationContext*, const Message&) { return makeResponse(Message{}); });

    // Iteration 2: burst is exhausted; rate limiter rejects immediately without calling
    // sepHandleRequest. Capture the sunk rejection response; the callback overload of expect()
    // blocks until the handler returns, so body is populated before the next expect() call.
    auto input = makeOpMsg();
    expect<Event::sessionSourceMessage>(input);
    Message response;
    expect<Event::sessionSinkMessage>([&](const Message& m) {
        response = m;
        return Status::OK();
    });

    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();

    ASSERT_EQ(response.header().getResponseToMsgId(), input.header().getId());
    auto opmsg = OpMsg::parse(response);
    ASSERT_EQ(getStatusFromCommandResult(opmsg.body).code(),
              ErrorCodes::IngressRequestRateLimitExceeded);
    ASSERT_TRUE(hasErrorLabels(opmsg.body,
                               {ErrorLabel::kSystemOverloadedError,
                                ErrorLabel::kRetryableError,
                                ErrorLabel::kNoWritesPerformed}));

    const auto stats = getRateLimiterStatsDelta();
    ASSERT_EQ(stats.attemptedAdmissions, 2);
    ASSERT_EQ(stats.successfulAdmissions, 1);
    ASSERT_EQ(stats.rejectedAdmissions, 1);
    ASSERT_EQ(stats.addedToQueue, 0);
}

// The egress response rate limiter paces IRRL rejection replies, but only when
// egressResponseRateLimiterEnabled is set. It defaults to off, so a rejection reply must reach the
// wire without the limiter ever being consulted.
TEST_F(IngressRequestRateLimiterTest, RejectionSkipsEgressResponseRateLimiterWhenDisabled) {
    enableRateOverrideBehaviorWithSpecifiedBurstSize(1.0);

    const auto body = sinkOneRejectionReply();

    ASSERT_EQ(getStatusFromCommandResult(body).code(), ErrorCodes::IngressRequestRateLimitExceeded);
    ASSERT_EQ(getRateLimiterStatsDelta().rejectedAdmissions, 1);
    ASSERT_EQ(getEgressAttemptedAdmissionsDelta(), 0);
}

// The two limiters are independently switchable: the ingress limiter stays enabled by the fixture
// while the egress limiter is turned on here, and the rejection reply now passes through it. The
// egress rate is left at its default maximum, so the reply is admitted without any pacing delay.
TEST_F(IngressRequestRateLimiterTest, RejectionEngagesEgressResponseRateLimiterWhenEnabled) {
    unittest::ServerParameterGuard egressLimiterEnabled{"egressResponseRateLimiterEnabled", true};
    enableRateOverrideBehaviorWithSpecifiedBurstSize(1.0);

    const auto body = sinkOneRejectionReply();

    ASSERT_EQ(getStatusFromCommandResult(body).code(), ErrorCodes::IngressRequestRateLimitExceeded);
    ASSERT_EQ(getRateLimiterStatsDelta().rejectedAdmissions, 1);
    ASSERT_EQ(getEgressAttemptedAdmissionsDelta(), 1);
}

TEST_F(IngressRequestRateLimiterTest, QueueDepthExceededRejectionHasExpectedErrorLabels) {
    enableRateOverrideBehaviorWithSpecifiedBurstSize(1.0);
    unittest::ServerParameterGuard queueDepth{"ingressRequestAdmissionMaxQueueDepth", 1};

    startSession();

    // Iteration 1: burst is available; consume it with a fire-and-forget request.
    expect<Event::sessionSourceMessage>(setMoreToCome(makeOpMsg()));
    runSepHandleRequest([](OperationContext*, const Message&) { return makeResponse(Message{}); });

    // Fill the single queue slot using a separate client so that the session's iter 2 request
    // finds the queue at capacity. The session_workflow blocks in sessionSourceMessage.pop()
    // until we push a handler, so filling the queue here is safe from races.
    auto queueFillerClient =
        getServiceContext()->getService()->makeClient("queue-depth-rejection-test");
    ASSERT_TRUE(
        IngressRequestRateLimiter::get(getServiceContext()).admitRequest(queueFillerClient.get()));
    ASSERT_TRUE(
        IngressRequestRateLimiter::hasDeferredAdmissionToken_forTest(queueFillerClient.get()));

    // Iteration 2: queue is full; rate limiter rejects immediately. Capture the sunk rejection
    // response; the callback overload of expect() blocks until the handler returns.
    expect<Event::sessionSourceMessage>(makeOpMsg());
    BSONObj body;
    expect<Event::sessionSinkMessage>([&](const Message& m) {
        body = OpMsg::parse(m).body.getOwned();
        return Status::OK();
    });

    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();

    // Release the queue slot held by the filler client.
    IngressRequestRateLimiter::clearDeferredAdmissionToken(queueFillerClient.get());

    ASSERT_EQ(getStatusFromCommandResult(body).code(), ErrorCodes::IngressRequestRateLimitExceeded);
    ASSERT_TRUE(hasErrorLabels(body,
                               {ErrorLabel::kSystemOverloadedError,
                                ErrorLabel::kRetryableError,
                                ErrorLabel::kNoWritesPerformed}));

    const auto stats = getRateLimiterStatsDelta();
    ASSERT_EQ(stats.attemptedAdmissions, 3);  // iter1 + queue-filler + iter2
    ASSERT_EQ(stats.successfulAdmissions, 1);
    ASSERT_EQ(stats.rejectedAdmissions, 1);
    ASSERT_EQ(stats.addedToQueue, 1);
}

// Verifies that logical input bytes are counted even when the rate limiter immediately rejects a
// request, i.e. hitLogicalIn runs before the admission decision.
TEST_F(IngressRequestRateLimiterTest, RejectedRequestCountsLogicalBytesIn) {
    enableRateOverrideBehaviorWithSpecifiedBurstSize(1.0);

    startSession();

    // Iter 1: consume the burst with a fire-and-forget to avoid sinking a response.
    expect<Event::sessionSourceMessage>(setMoreToCome(makeOpMsg()));
    runSepHandleRequest([](OperationContext*, const Message&) { return makeResponse(Message{}); });

    // Snapshot after iter 1 so the diff captures only the rejected iter 2 request.
    auto before = test::NetworkConnectionStats::get(NetworkCounter::ConnectionType::kIngress);

    // Iter 2: burst exhausted; rate limiter rejects immediately without dispatching to SEP.
    auto rejectedMsg = makeOpMsg();
    expect<Event::sessionSourceMessage>(rejectedMsg);
    BSONObj body;
    expect<Event::sessionSinkMessage>([&](const Message& m) {
        body = OpMsg::parse(m).body.getOwned();
        return Status::OK();
    });

    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();

    // Verify the sunk response was a rate-limit rejection so the byte-count assertion below is
    // actually exercising the rejected-request path.
    ASSERT_EQ(getStatusFromCommandResult(body).code(), ErrorCodes::IngressRequestRateLimitExceeded);
    ASSERT_TRUE(hasErrorLabels(body,
                               {ErrorLabel::kSystemOverloadedError,
                                ErrorLabel::kRetryableError,
                                ErrorLabel::kNoWritesPerformed}));

    auto diff = test::NetworkConnectionStats::get(NetworkCounter::ConnectionType::kIngress)
                    .getDifference(before);
    ASSERT_EQ(diff.logicalBytesIn, rejectedMsg.size());
}

class RateLimitRejectionResponseTest : public unittest::Test {
protected:
    /** Build a real OP_MSG input with a non-trivial body and the given requestId. */
    static Message makeOpMsgInput() {
        constexpr uint32_t kNoFlags = 0;
        auto m = rpc::test::OpMsgBytes{kNoFlags,
                                       rpc::test::kBodySection,
                                       fromjson("{insert: 'c', '$db': 'd', documents: [{x: 1}]}")}
                     .done();
        return m;
    }

    static Message makeOpQueryInput() {
        return makeMessage(NetworkOp::dbQuery, [](auto&) {});
    }

    /**
     * Produces two responses through the fast, cached OP_MSG path and the slower legacy opcode
     * path.
     *
     * Asserts that:
     *  - The OP_MSG and OP_QUERY response bodies are equivalent.
     *  - The error code in the response is IngresRequestRateLimitExceeded
     *
     * It then passes the parsed body to the provided function for additional assertions.
     */
    void runTest(std::function<void(BSONObj)> test) {
        auto opMsgInput = makeOpMsgInput();
        Message opMsgResponse = makeDbResponseErrorForRateLimiting(opMsgInput).response;
        const auto opMsgBody = OpMsg::parse(opMsgResponse).body;
        LOGV2(12602701, "Parsed OP_MSG response", "response"_attr = opMsgBody);
        ASSERT_EQ(getStatusFromCommandResult(opMsgBody).code(),
                  ErrorCodes::IngressRequestRateLimitExceeded);

        auto opQueryInput = makeOpQueryInput();
        Message opQueryResponse = makeDbResponseErrorForRateLimiting(opQueryInput).response;
        auto opQueryBody = rpc::LegacyReply(&opQueryResponse);
        LOGV2(
            12602702, "Parsed OP_QUERY response", "response"_attr = opQueryBody.getCommandReply());
        ASSERT_BSONOBJ_EQ(opQueryBody.getCommandReply(), opMsgBody);

        // Only need to run test with one body, since we've already asserted that both the OP_MSG
        // and OP_QUERY bodies are equivalent.
        test(opMsgBody);
    }
};

TEST_F(RateLimitRejectionResponseTest, DefaultRateLimitRejectionResponse) {
    runTest([&](auto body) {
        ASSERT_EQ(getStatusFromCommandResult(body).code(),
                  ErrorCodes::IngressRequestRateLimitExceeded);
        ASSERT_TRUE(hasErrorLabels(body,
                                   {ErrorLabel::kSystemOverloadedError,
                                    ErrorLabel::kRetryableError,
                                    ErrorLabel::kNoWritesPerformed}));
        // With the default (disabled) externalClientBaseBackoffMS, neither path emits
        // baseBackoffMS.
        ASSERT_FALSE(body.hasField(kBaseBackoffMSFieldName));
    });
}

/**
 * When the externalClientBaseBackoffMS server parameter is positive, the fast path must stamp the
 * live value into the cached `baseBackoffMS` slot and stay byte-equivalent to the slow path.
 */
TEST_F(RateLimitRejectionResponseTest, BaseBackoffMsStampedIntoFastPathWhenEnabled) {
    constexpr long long kBaseBackoffMS = 1500;
    unittest::ServerParameterGuard retryGuard{"externalClientBaseBackoffMS", kBaseBackoffMS};

    runTest([&](auto body) {
        ASSERT_EQ(getStatusFromCommandResult(body).code(),
                  ErrorCodes::IngressRequestRateLimitExceeded);
        ASSERT_TRUE(hasErrorLabels(body,
                                   {ErrorLabel::kSystemOverloadedError,
                                    ErrorLabel::kRetryableError,
                                    ErrorLabel::kNoWritesPerformed}));
        ASSERT_TRUE(body.hasField(kBaseBackoffMSFieldName));
        ASSERT_EQ(body[kBaseBackoffMSFieldName].Long(), kBaseBackoffMS);
    });
}

/**
 * Two rejections at different live baseBackoffMS values must each reflect the value in effect at
 * the time of the call. The cached template only reserves space, it does not freeze the value.
 */
TEST_F(RateLimitRejectionResponseTest, BaseBackoffMsReflectsLiveParameterValue) {
    {
        unittest::ServerParameterGuard guard{"externalClientBaseBackoffMS", 100};
        runTest([&](auto body) { ASSERT_EQ(body[kBaseBackoffMSFieldName].Long(), 100); });
    }
    {
        unittest::ServerParameterGuard guard{"externalClientBaseBackoffMS", 9999};
        runTest([&](auto body) { ASSERT_EQ(body[kBaseBackoffMSFieldName].Long(), 9999); });
    }
}

TEST_F(RateLimitRejectionResponseTest, AllowRetriesFalseOmitsRetryableErrorLabel) {
    {
        unittest::ServerParameterGuard retryGuard{"ingressRequestRateLimiterAllowRetries", false};
        runTest([&](auto body) {
            ASSERT_TRUE(hasErrorLabels(
                body, {ErrorLabel::kSystemOverloadedError, ErrorLabel::kNoWritesPerformed}));
            ASSERT_FALSE(body.hasField(kBaseBackoffMSFieldName));
        });
    }

    // Once the parameter is reset, the label should be appended again.
    runTest([&](auto body) {
        ASSERT_TRUE(hasErrorLabels(body,
                                   {ErrorLabel::kSystemOverloadedError,
                                    ErrorLabel::kRetryableError,
                                    ErrorLabel::kNoWritesPerformed}));
        ASSERT_FALSE(body.hasField(kBaseBackoffMSFieldName));
    });
}

TEST_F(RateLimitRejectionResponseTest, AllowRetriesFalseBaseBackoffMs) {
    unittest::ServerParameterGuard retryGuard{"ingressRequestRateLimiterAllowRetries", false};
    unittest::ServerParameterGuard retryMsGuard{"externalClientBaseBackoffMS", 1234};

    runTest([&](auto body) {
        ASSERT_EQ(getStatusFromCommandResult(body).code(),
                  ErrorCodes::IngressRequestRateLimitExceeded);
        ASSERT_TRUE(hasErrorLabels(
            body, {ErrorLabel::kSystemOverloadedError, ErrorLabel::kNoWritesPerformed}));
        ASSERT_FALSE(body.hasField(kBaseBackoffMSFieldName));
    });
}

// Each fast-path call allocates a fresh buffer, so two consecutive rejections must not share state.
TEST_F(RateLimitRejectionResponseTest, IndependentBuffersForConsecutiveRejections) {
    auto inputA = makeOpMsgInput();
    auto inputB = makeOpMsgInput();

    Message respA = makeDbResponseErrorForRateLimiting(inputA).response;
    Message respB = makeDbResponseErrorForRateLimiting(inputB).response;

    // Distinct buffers: mutating one must not affect the other.
    ASSERT_NE(respA.buf(), respB.buf())
        << "fast path returned aliased buffers for two consecutive rejections; rejection "
           "responses must own their own SharedBuffer so that in-place mutations by "
           "_acceptResponse (setId / setResponseToMsgId / appendChecksum) cannot leak between "
           "iterations";

    // Mutating respA's flags (mimicking what _acceptResponse does on a checksumed connection)
    // must not be visible on respB.
    OpMsg::setFlag(&respA, OpMsg::kChecksumPresent);
    ASSERT_TRUE(OpMsg::isFlagSet(respA, OpMsg::kChecksumPresent));
    ASSERT_FALSE(OpMsg::isFlagSet(respB, OpMsg::kChecksumPresent))
        << "setFlag on respA leaked into respB, the two responses are aliasing memory";
}

// Test that the reserved slack is used (no realloc) and that the resulting checksum is valid.
TEST_F(RateLimitRejectionResponseTest, AppendChecksumUsesReservedSlackAndIsValid) {
    auto inputMsg = makeOpMsgInput();
    Message resp = makeDbResponseErrorForRateLimiting(inputMsg).response;

    const auto capacityBefore = resp.capacity();
    const char* const bufBefore = resp.buf();

    OpMsg::appendChecksum(&resp);

    ASSERT_TRUE(OpMsg::isFlagSet(resp, OpMsg::kChecksumPresent));
    ASSERT_EQ(resp.capacity(), capacityBefore)
        << "appendChecksum reallocated the rejection response";
    ASSERT_EQ(resp.buf(), bufBefore) << "rejection response buffer moved during appendChecksum";

    // OpMsg::parse recomputes and validates the trailing checksum, so a successful parse proves the
    // checksum written by appendChecksum is correct for the rejection response bytes.
    OpMsg::parse(resp);
}

class StepRunnerSessionWorkflowTest : public SessionWorkflowTest {
public:
    /**
     * Concisely encode the ways this test might respond to mock events.
     * The OK Result contents depend on which Event it's responding to.
     */
#define ACTION_TABLE(X)                                                       \
    X(basic)      /* OK result for a basic (request and response) command. */ \
    X(exhaust)    /* OK result for a exhuast command. */                      \
    X(moreToCome) /* OK result for a fire-and-forget command. */              \
    /**/                                                                      \
    X(errTerminate)  /* External termination via the ServiceEntryPoint. */    \
    X(errDisconnect) /* Socket disconnection by peer. */                      \
    X(errNetwork)    /* Unspecified network failure (host unreachable). */    \
    X(errShutdown)   /* System shutdown. */                                   \
    X(errArbitrary)  /* An arbitrary miscellaneous error. */

#define X(e) e,
    enum class Action { ACTION_TABLE(X) };
#undef X

    friend std::string_view toString(Action action) {
#define X(a) #a ""sv,
        return std::array{ACTION_TABLE(X)}[static_cast<size_t>(action)];
#undef X
    }

    /**
     * Given a list of steps, performs a series of tests exercising that list.
     *
     * The `run()` function performs a set of variations on the steps, failing
     * further and further along the way, with different errors tried at each
     * step.
     *
     * It first sets a baseline by running all the steps without injecting
     * failure. Then it checks each failure condition for each step in the
     * sequence. For example, if we have steps[NS] and failure conditions
     * fails[NF], it will run these pseudocode trials:
     *
     *   // First, no errors.
     *   { steps[0](OK); steps[1](OK); ... steps[NS-1](OK); }
     *
     *   // Inject each kind of failure at steps[0].
     *   { steps[0](fails[0]); }
     *   { steps[0](fails[1]); }
     *   ... and so on for fails[NF].
     *
     *   // Now let steps[0] succeed, but inject each kind of failure at steps[1].
     *   { steps[0](OK); steps[1](fails[0]); }
     *   { steps[0](OK); steps[1](fails[1]); }
     *   ... and so on for fails[NF].
     *
     *   // And so on the NS steps....
     */
    class RunAllErrorsAtAllSteps {
    public:
        /** The set of failures is hardcoded. */
        static constexpr std::array fails{Action::errTerminate,
                                          Action::errDisconnect,
                                          Action::errNetwork,
                                          Action::errShutdown,
                                          Action::errArbitrary};

        /** Encodes a response to `event` by taking `action`. */
        struct Step {
            Event event;
            Action action = Action::basic;
        };

        // The final step is assumed to have `errDisconnect` as an action,
        // yielding an implied `kEnd` step.
        RunAllErrorsAtAllSteps(SessionWorkflowTest* fixture, std::deque<Step> steps)
            : _fixture{fixture}, _steps{[&, at = steps.size() - 1] {
                  return _appendTermination(std::move(steps), at, Action::errDisconnect);
              }()} {}

        /**
         * Run all of the trials specified by the constructor.
         */
        void run() {
            const std::deque<Step> baseline(_steps.begin(), _steps.end());
            LOGV2(5014106, "Running one entirely clean run");
            _runSteps(baseline);
            // Incrementally push forward the step where we fail.
            for (size_t failAt = 0; failAt + 1 < baseline.size(); ++failAt) {
                LOGV2(6742614, "Injecting failures", "failAt"_attr = failAt);
                for (auto fail : fails)
                    _runSteps(_appendTermination(baseline, failAt, fail));
            }
        }

    private:
        /**
         * Returns a new steps sequence, formed by copying the specified `q`, and
         * modifying the copy to be terminated with a `fail` at the `failAt` index.
         */
        std::deque<Step> _appendTermination(std::deque<Step> q, size_t failAt, Action fail) const {
            LOGV2(6742617, "appendTermination", "fail"_attr = fail, "failAt"_attr = failAt);
            invariant(failAt < q.size());
            q.erase(q.begin() + failAt + 1, q.end());
            q.back().action = fail;
            q.push_back({Event::sepEndSession});
            return q;
        }

        template <typename T>
        void _dumpTransitions(const T& q) {
            BSONArrayBuilder bab;
            for (auto&& t : q) {
                BSONObjBuilder{bab.subobjStart()}
                    .append("event", toString(t.event))
                    .append("action", toString(t.action));
            }
            LOGV2(6742615, "Run transitions", "transitions"_attr = bab.arr());
        }

        template <Event e, std::enable_if_t<std::is_void_v<EventResultT<e>>, int> = 0>
        void _setExpectation() {
            _fixture->expect<e>();
        }

        // The scenario generator will try to inject an error status into
        // functions That don't report errors, so that injected Status must be ignored.
        template <Event e, std::enable_if_t<std::is_void_v<EventResultT<e>>, int> = 0>
        void _setExpectation(Status) {
            _fixture->expect<e>();
        }

        template <Event e, std::enable_if_t<!std::is_void_v<EventResultT<e>>, int> = 0>
        void _setExpectation(EventResultT<e> r) {
            _fixture->expect<e>(std::move(r));
        }

        template <Event event>
        void injectStep(const Action& action) {
            LOGV2_DEBUG(6872301, 3, "Inject step", "event"_attr = event, "action"_attr = action);
            switch (action) {
                case Action::errTerminate: {
                    // Has a side effect of simulating a ServiceEntryPoint shutdown
                    // before responding with a shutdown error.
                    auto pf = std::make_shared<PromiseAndFuture<void>>();
                    _fixture->injectMockResponse<event>([this, pf](auto&&...) {
                        _fixture->sessionManager()->endAllSessionsNoTagMask();
                        pf->promise.emplaceValue();
                        if constexpr (std::is_void_v<EventResultT<event>>) {
                            return;
                        } else {
                            return kShutdownError;
                        }
                    });
                    pf->future.get();
                } break;
                case Action::errDisconnect:
                    _setExpectation<event>(kClosedSessionError);
                    break;
                case Action::errNetwork:
                    _setExpectation<event>(kNetworkError);
                    break;
                case Action::errShutdown:
                    _setExpectation<event>(kShutdownError);
                    break;
                case Action::errArbitrary:
                    _setExpectation<event>(kArbitraryError);
                    break;
                case Action::basic:
                case Action::exhaust:
                case Action::moreToCome:
                    if constexpr (event == Event::sepEndSession) {
                        _setExpectation<event>();
                        return;
                    } else if constexpr (event == Event::sessionWaitForData ||
                                         event == Event::sessionSinkMessage) {
                        _setExpectation<event>(Status::OK());
                        return;
                    } else if constexpr (event == Event::sessionSourceMessage) {
                        Message m = makeOpMsg();
                        if (action == Action::exhaust)
                            m = setExhaustSupported(m);
                        _setExpectation<event>(StatusWith{std::move(m)});
                        return;
                    } else if constexpr (event == Event::sepHandleRequest) {
                        switch (action) {
                            case Action::basic:
                                _setExpectation<event>(StatusWith{makeResponse(makeOpMsg())});
                                return;
                            case Action::exhaust:
                                _setExpectation<event>(
                                    StatusWith{setExhaust(makeResponse(makeOpMsg()))});
                                return;
                            case Action::moreToCome:
                                _setExpectation<event>(StatusWith{DbResponse{}});
                                return;
                            default:
                                MONGO_UNREACHABLE;
                        }
                        break;
                    }
                    break;
            }
        }

        void injectStep(const Step& t) {
            // The event table is expanded to generate the cases of a switch,
            // effectively transforming the runtime value `t.event` into a
            // template parameter. The `sig` is unused in the expansion.
            switch (t.event) {
#define X(e, sig)                       \
    case Event::e:                      \
        injectStep<Event::e>(t.action); \
        break;
                EVENT_TABLE(X)
#undef X
            }
        }

        /** Start a new session, run the `steps` sequence, and join the session. */
        void _runSteps(std::deque<Step> q) {
            _dumpTransitions(q);
            _fixture->initializeNewSession();
            _fixture->startSession();
            for (; !q.empty(); q.pop_front())
                injectStep(q.front());
            _fixture->joinSessions();
        }

        SessionWorkflowTest* _fixture;
        std::deque<Step> _steps;
    };

    void runSteps(std::deque<RunAllErrorsAtAllSteps::Step> steps) {
        RunAllErrorsAtAllSteps{this, steps}.run();
    }

    std::deque<RunAllErrorsAtAllSteps::Step> defaultLoop() const {
        return {
            {Event::sessionSourceMessage},
            {Event::sepHandleRequest},
            {Event::sessionSinkMessage},
            {Event::sessionSourceMessage},
        };
    }

    std::deque<RunAllErrorsAtAllSteps::Step> exhaustLoop() const {
        return {
            {Event::sessionSourceMessage, Action::exhaust},
            {Event::sepHandleRequest, Action::exhaust},
            {Event::sessionSinkMessage},
            {Event::sepHandleRequest},
            {Event::sessionSinkMessage},
            {Event::sessionSourceMessage},
        };
    }

    std::deque<RunAllErrorsAtAllSteps::Step> moreToComeLoop() const {
        return {
            {Event::sessionSourceMessage, Action::moreToCome},
            {Event::sepHandleRequest, Action::moreToCome},
            {Event::sessionSourceMessage},
            {Event::sepHandleRequest},
            {Event::sessionSinkMessage},
            {Event::sessionSourceMessage},
        };
    }
};

TEST_F(StepRunnerSessionWorkflowTest, DefaultLoop) {
    runSteps(defaultLoop());
}

TEST_F(StepRunnerSessionWorkflowTest, ExhaustLoop) {
    runSteps(exhaustLoop());
}

TEST_F(StepRunnerSessionWorkflowTest, MoreToComeLoop) {
    runSteps(moreToComeLoop());
}

TEST_F(SessionWorkflowTest, OversizedDecompressedMessage) {
    auto* authzManager = AuthorizationManager::get(getServiceContext()->getService());
    authzManager->setAuthEnabled(true);
    ScopeGuard resetAuth([authzManager] { authzManager->setAuthEnabled(false); });

    auto& registry = MessageCompressorRegistry::get();
    const auto& compressorNames = registry.getCompressorNames();
    if (std::ranges::find(compressorNames, "snappy") == compressorNames.end()) {
        registry.setSupportedCompressors({"snappy"});
        registry.registerImplementation(std::make_unique<SnappyMessageCompressor>());
        uassertStatusOK(registry.finalizeSupportedCompressors());
    }

    unittest::ServerParameterGuard maxSizeController{"preAuthMaximumMessageSizeBytes", 1024};

    startSession();

    const size_t bufferSize = MsgData::MsgDataHeaderSize + CompressionHeader::size();
    auto buffer = SharedBuffer::allocate(bufferSize);
    MsgData::View msgView(buffer.get());
    msgView.setId(1);
    msgView.setResponseToMsgId(0);
    msgView.setOperation(dbCompressed);
    msgView.setLen(bufferSize);

    DataRangeCursor cursor(msgView.data(), msgView.data() + msgView.dataLen());
    const auto snappyId = static_cast<MessageCompressorId>(MessageCompressor::kSnappy);
    CompressionHeader header(dbMsg, 2048, snappyId);
    header.serialize(&cursor);

    expect<Event::sessionSourceMessage>(StatusWith{Message(buffer)});

    expect<Event::sepEndSession>();
    joinSessions();
}

/** Builds a minimal opReply (OP_QUERY response) message using LegacyReplyBuilder. */
Message makeOpReplyMsg() {
    rpc::LegacyReplyBuilder builder;
    builder.setRawCommandReply(BSONObjBuilder{}.append("ok", 1).obj());
    return builder.done();
}

/** Builds a message with the given opcode by patching the header of an OP_MSG. */
Message makeMessageWithOpcode(NetworkOp op) {
    Message msg = makeOpMsg();
    msg.header().setOperation(op);
    return msg;
}

TEST_F(SessionWorkflowTest, ResponseWithOpReplyOpcodeIsAccepted) {
    startSession();
    expect<Event::sessionSourceMessage>(makeOpMsg());
    expect<Event::sepHandleRequest>(makeResponse(makeOpReplyMsg()));
    expect<Event::sessionSinkMessage>(Status::OK());
    expect<Event::sessionSourceMessage>(kClosedSessionError);
    expect<Event::sepEndSession>();
    joinSessions();
}

using SessionWorkflowTestDeathTest = SessionWorkflowTest;
DEATH_TEST_F(SessionWorkflowTestDeathTest,
             ExhaustResponseWithOpReplyOpcodeTriggersInvariant,
             "Exhaust response must use OP_MSG opcode") {
    startSession();
    expect<Event::sessionSourceMessage>(setExhaustSupported(makeOpMsg()));
    expect<Event::sepHandleRequest>(setExhaust(makeResponse(makeOpReplyMsg())));
    joinSessions();
}

DEATH_TEST_F(SessionWorkflowTestDeathTest,
             ResponseWithUnsupportedOpcodeTriggersInvariant,
             "Response uses unsupported opcode") {
    startSession();
    expect<Event::sessionSourceMessage>(makeOpMsg());
    expect<Event::sepHandleRequest>(makeResponse(makeMessageWithOpcode(dbCompressed)));
    joinSessions();
}

}  // namespace
}  // namespace mongo::transport
