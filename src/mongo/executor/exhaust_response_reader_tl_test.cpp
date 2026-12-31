// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/executor/exhaust_response_reader_tl.h"

#include "mongo/base/error_codes.h"
#include "mongo/client/async_client.h"
#include "mongo/client/rpc_local_timing.h"
#include "mongo/db/database_name.h"
#include "mongo/executor/async_client_factory.h"
#include "mongo/executor/remote_command_request.h"
#include "mongo/executor/remote_command_response.h"
#include "mongo/executor/rpc_local_timing.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/rpc/message.h"
#include "mongo/stdx/thread.h"
#include "mongo/transport/mock_session.h"
#include "mongo/transport/test_fixtures.h"
#include "mongo/transport/transport_layer.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/cancellation.h"
#include "mongo/util/concurrency/notification.h"
#include "mongo/util/duration.h"
#include "mongo/util/net/hostandport.h"
#include "mongo/util/time_support.h"

#include <memory>
#include <string_view>

namespace mongo::executor {
namespace {

class ExhaustResponseReaderTLTest : public unittest::Test {
public:
    using Canceller = ExhaustResponseReaderTL::InFlightReadCanceller;

    Canceller state;
};

TEST_F(ExhaustResponseReaderTLTest, CancellationBeforeReadIsRemembered) {
    state.cancel();
    auto read = state.startRead();
    ASSERT_TRUE(read.token.isCanceled());
}

TEST_F(ExhaustResponseReaderTLTest, CancellationReachesActiveRead) {
    auto read = state.startRead();
    ASSERT_FALSE(read.token.isCanceled());

    state.cancel();
    ASSERT_TRUE(read.token.isCanceled());
}

TEST_F(ExhaustResponseReaderTLTest, CompletedReadIsNotCanceled) {
    auto read = state.startRead();
    ASSERT_FALSE(state.finishRead(read.id));

    state.cancel();

    ASSERT_FALSE(read.token.isCanceled());
    ASSERT_FALSE(read.token.isCancelable());
}

TEST_F(ExhaustResponseReaderTLTest, CancellationBetweenReadsReachesOnlyNextRead) {
    auto first = state.startRead();
    state.finishRead(first.id);

    state.cancel();

    auto second = state.startRead();
    ASSERT_FALSE(first.token.isCanceled());
    ASSERT_TRUE(second.token.isCanceled());
}

TEST_F(ExhaustResponseReaderTLTest, LocalCancellationDoesNotCancelLaterReads) {
    auto first = state.startRead();

    state.cancelRead(first.id);

    ASSERT_TRUE(first.token.isCanceled());
    ASSERT_TRUE(state.finishRead(first.id));
    auto second = state.startRead();
    ASSERT_FALSE(second.token.isCanceled());
    ASSERT_TRUE(second.token.isCancelable());
}

TEST_F(ExhaustResponseReaderTLTest, LateLocalCancellationDoesNotCancelNextRead) {
    auto first = state.startRead();
    state.finishRead(first.id);
    auto second = state.startRead();
    ASSERT_NE(first.id, second.id);

    state.cancelRead(first.id);

    ASSERT_FALSE(first.token.isCanceled());
    ASSERT_FALSE(second.token.isCanceled());
    ASSERT_TRUE(second.token.isCancelable());
    state.cancel();
    ASSERT_TRUE(second.token.isCanceled());
}

TEST_F(ExhaustResponseReaderTLTest, LateReadCompletionDoesNotReleaseNextRead) {
    auto first = state.startRead();
    state.cancelRead(first.id);
    auto second = state.startRead();
    state.finishRead(first.id);

    ASSERT_TRUE(second.token.isCancelable());
    state.cancel();
    ASSERT_TRUE(second.token.isCanceled());
}

TEST_F(ExhaustResponseReaderTLTest, CancellationAfterFinishDoesNotReachActiveRead) {
    auto read = state.startRead();
    state.finish();
    state.cancel();

    ASSERT_FALSE(read.token.isCanceled());
}

TEST_F(ExhaustResponseReaderTLTest, ReadAfterFinishIsAlreadyCanceled) {
    auto first = state.startRead();
    state.finish();
    auto second = state.startRead();

    ASSERT_TRUE(second.token.isCanceled());
}

using namespace std::literals::string_view_literals;

/**
 * A timer that throws synchronously from waitUntil(). This is the narrow seam needed to exercise
 * ExhaustResponseReaderTL::next()'s unwinding path: the throw happens during timeout/cancellation
 * setup, before any transport read is initiated.
 *
 * `throwOnFirstWait` selects which waitUntil() call throws. A reader whose first next() returns
 * the cached initial response still runs timeout setup, so both the cached-initial call and the
 * first read-initiating call can be made to throw.
 */
class ThrowingTimer final : public transport::ReactorTimer {
public:
    explicit ThrowingTimer(bool throwOnFirstWait) : _throwOnFirstWait(throwOnFirstWait) {}

    void cancel(const BatonHandle& = nullptr) override {}

    Future<void> waitUntil(Date_t, const BatonHandle& = nullptr) override {
        const bool firstWait = _calls++ == 0;
        if (_throwOnFirstWait || !firstWait) {
            uasserted(ErrorCodes::HostUnreachable, "mock timer failure");
        }
        // Intentionally never completes; nothing in these tests waits on this future, so the
        // promise being dropped (yielding BrokenPromise on the future side) is fine.
        return makePromiseFuture<void>().future;
    }

private:
    const bool _throwOnFirstWait;
    int _calls = 0;
};

/**
 * A Reactor whose timers throw synchronously from waitUntil(); see ThrowingReactorTimer.
 */
class ThrowingReactor final : public transport::Reactor {
public:
    explicit ThrowingReactor(bool throwOnFirstWait) : _throwOnFirstWait(throwOnFirstWait) {}

    void run() override {}
    void stop() override {}
    void drain() override {}

    // Runs tasks inline so timer setup executes on the test thread.
    void schedule(Task task) override {
        task(Status::OK());
    }

    std::unique_ptr<transport::ReactorTimer> makeTimer() override {
        return std::make_unique<ThrowingTimer>(_throwOnFirstWait);
    }

    std::chrono::system_clock::time_point systemTime() override {
        return std::chrono::system_clock::now();
    }

    void appendStats(BSONObjBuilder&, bool) const override {}

private:
    const bool _throwOnFirstWait;
};

/** A session whose reads always fail, so any read initiated through it completes non-OK. */
class FailingReadSession final : public transport::MockSessionBase {
public:
    transport::TransportLayer* getTransportLayer() const override {
        return nullptr;
    }
    void end() override {}
    bool isConnected() override {
        return true;
    }
    Status waitForData() override {
        return Status::OK();
    }
    Future<void> asyncWaitForData() override {
        return Future<void>::makeReady();
    }
    Status sinkMessage(Message) override {
        return Status::OK();
    }
    Future<void> asyncSinkMessage(Message, const BatonHandle& = nullptr) override {
        return Future<void>::makeReady();
    }
    StatusWith<Message> sourceMessage() override {
        return Status(ErrorCodes::HostUnreachable, "intentional read failure");
    }
    Future<Message> asyncSourceMessage(const BatonHandle& = nullptr) override {
        return Status(ErrorCodes::HostUnreachable, "intentional read failure");
    }
};

/** A client handle backed by a real AsyncDBClient over a FailingReadSession. */
class FailingReadAsyncClientHandle final : public AsyncClientFactory::AsyncClientHandle {
public:
    FailingReadAsyncClientHandle()
        : _client(AsyncDBClient::create(HostAndPort("localhost", 27017),
                                        std::make_shared<FailingReadSession>(),
                                        /*svcCtx=*/nullptr,
                                        std::make_shared<transport::test::InlineReactor>())) {}

    AsyncDBClient& getClient() override {
        return *_client;
    }
    void startAcquiredTimer() override {}
    std::shared_ptr<Timer> getAcquiredTimer() override {
        return nullptr;
    }
    void indicateSuccess() override {
        ++successes;
    }
    void indicateFailure(Status) override {
        ++failures;
    }
    void indicateFailure(Status, ErrorCodes::Error) override {
        ++failures;
    }
    void indicateUsed() override {}

    int successes = 0;
    int failures = 0;

private:
    std::shared_ptr<AsyncDBClient> _client;
};

class NoopAsyncClientHandle final : public AsyncClientFactory::AsyncClientHandle {
public:
    AsyncDBClient& getClient() override {
        MONGO_UNREACHABLE;
    }
    void startAcquiredTimer() override {}
    std::shared_ptr<Timer> getAcquiredTimer() override {
        return nullptr;
    }
    void indicateSuccess() override {}
    void indicateFailure(Status) override {}
    void indicateFailure(Status, ErrorCodes::Error) override {}
    void indicateUsed() override {}
};

RemoteCommandRequest makeRequest(Milliseconds timeout) {
    return RemoteCommandRequest(HostAndPort("localhost", 27017),
                                DatabaseName::kAdmin,
                                BSON("hello" << 1),
                                BSONObj(),
                                /*opCtx=*/nullptr,
                                timeout);
}

class ExhaustResponseReaderTimingTest : public unittest::Test {
protected:
    void setUp() override {
        if (!_capturer.canReadMetrics()) {
            GTEST_SKIP() << "Requires OTel metrics";
        }
        // Create the metric so the baseline read below does not fail on a missing instrument.
        RpcLocalTiming warmup;
        recordRpcLocalLatency(
            warmup, RpcLocalTimingKind::kExhaustContinuation, RpcLocalTimingMode::kAsync);
    }

    std::shared_ptr<ExhaustResponseReaderTL> makeReader(RemoteCommandResponse initialResponse,
                                                        Milliseconds timeout,
                                                        bool throwOnFirstWait) {
        return std::make_shared<ExhaustResponseReaderTL>(
            makeRequest(timeout),
            std::move(initialResponse),
            std::make_shared<NoopAsyncClientHandle>(),
            /*baton=*/nullptr,
            std::make_shared<ThrowingReactor>(throwOnFirstWait),
            CancellationToken::uncancelable());
    }

    std::shared_ptr<ExhaustResponseReaderTL> makeReaderWithClient(
        RemoteCommandResponse initialResponse,
        std::shared_ptr<AsyncClientFactory::AsyncClientHandle> client) {
        return std::make_shared<ExhaustResponseReaderTL>(
            makeRequest(RemoteCommandRequest::kNoTimeout),
            std::move(initialResponse),
            std::move(client),
            /*baton=*/nullptr,
            std::make_shared<ThrowingReactor>(/*throwOnFirstWait=*/false),
            CancellationToken::uncancelable());
    }

    int64_t getExhaustContinuationCount() {
        return _capturer
            .readInt64Histogram(otel::metrics::MetricNames::kNetworkRpcLocalLatency,
                                std::tuple{"exhaust_continuation"sv, "async"sv})
            .count;
    }

    otel::metrics::OtelMetricsCapturer _capturer;
};

// A throw during timeout/cancellation setup, before a read is initiated, still produces exactly
// one exhaust_continuation sample.
TEST_F(ExhaustResponseReaderTimingTest, SetupThrowRecordsOneContinuationSample) {
    auto initial =
        RemoteCommandResponse::make_forTest(BSON("ok" << 1), Microseconds{0}, /*moreToCome=*/true);
    auto reader = makeReader(std::move(initial), Milliseconds(500), /*throwOnFirstWait=*/false);

    // The first call returns the cached initial response without initiating a read.
    ASSERT_OK(reader->next().get().status);

    // The second call initiates a read, and its timeout setup throws before the read starts.
    const auto before = getExhaustContinuationCount();
    ASSERT_THROWS(reader->next(), DBException);
    const auto after = getExhaustContinuationCount();

    EXPECT_EQ(after, before + 1);
}

// A call that returns the cached initial response cannot manufacture a continuation sample, even
// when timeout setup throws, because no timing object is created for it.
TEST_F(ExhaustResponseReaderTimingTest, CachedInitialReplyRecordsNothing) {
    auto initial =
        RemoteCommandResponse::make_forTest(BSON("ok" << 1), Microseconds{0}, /*moreToCome=*/true);
    auto reader = makeReader(std::move(initial), Milliseconds(500), /*throwOnFirstWait=*/true);

    const auto before = getExhaustContinuationCount();
    ASSERT_THROWS(reader->next(), DBException);
    const auto after = getExhaustContinuationCount();

    EXPECT_EQ(after, before);
}

// Once the stream is finished, next() cannot initiate a read, so it records no sample.
TEST_F(ExhaustResponseReaderTimingTest, FinishedReaderDoesNotInitiateReadOrRecord) {
    auto initial =
        RemoteCommandResponse::make_forTest(BSON("ok" << 1), Microseconds{0}, /*moreToCome=*/false);
    auto reader =
        makeReaderWithClient(std::move(initial), std::make_shared<NoopAsyncClientHandle>());

    // The cached initial response has no moreToCome, which finishes the stream.
    ASSERT_OK(reader->next().get().status);

    const auto before = getExhaustContinuationCount();
    EXPECT_EQ(reader->next().get().status, ErrorCodes::ExhaustCommandFinished);
    EXPECT_EQ(getExhaustContinuationCount(), before);
}

// A read that is initiated and completes with an error still records exactly one continuation
// sample, and the error ends the stream.
TEST_F(ExhaustResponseReaderTimingTest, FailedReadRecordsOneContinuationSample) {
    auto initial =
        RemoteCommandResponse::make_forTest(BSON("ok" << 1), Microseconds{0}, /*moreToCome=*/true);
    auto client = std::make_shared<FailingReadAsyncClientHandle>();
    auto reader = makeReaderWithClient(std::move(initial), client);

    // The first call returns the cached initial response without initiating a read.
    ASSERT_OK(reader->next().get().status);

    // The second call initiates a read, which fails.
    const auto before = getExhaustContinuationCount();
    EXPECT_EQ(reader->next().get().status, ErrorCodes::HostUnreachable);
    EXPECT_EQ(getExhaustContinuationCount(), before + 1);
    EXPECT_EQ(client->failures, 1);
}

}  // namespace
}  // namespace mongo::executor
