// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/s/query/exec/cluster_client_cursor_impl.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/client.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/curop.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/feature_flag_test_gen.h"
#include "mongo/db/incremental_feature_rollout.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/query/query_stats/mock_key.h"
#include "mongo/db/query/query_tester/mock_version_info.h"
#include "mongo/db/service_context.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/s/query/exec/cluster_client_cursor_guard.h"
#include "mongo/s/query/exec/collect_query_stats_mongos.h"
#include "mongo/s/query/exec/router_exec_stage.h"
#include "mongo/s/query/exec/router_stage_mock.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/clock_source_mock.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/version.h"

#include <utility>

#include <boost/none.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

/**
 * RouterExecStage that throws a specified error code when next() is called. Models mongos-internal
 * stages that throw rather than returning a non-OK Status (defense-in-depth path).
 */
class RouterStageThrowingMock final : public RouterExecStage {
public:
    RouterStageThrowingMock(OperationContext* opCtx, ErrorCodes::Error code)
        : RouterExecStage(opCtx), _code(code) {}

    StatusWith<ClusterQueryResult> next() final {
        uasserted(_code, "test-induced error");
        MONGO_UNREACHABLE;
    }

    void kill(OperationContext*) final {}
    bool remotesExhausted() const final {
        return false;
    }

private:
    ErrorCodes::Error _code;
};

/**
 * RouterExecStage that returns a non-OK StatusWith when next() is called. Models the production
 * path where shard errors travel back to mongos as Status values via AsyncResultsMerger, not as
 * thrown exceptions.
 */
class RouterStageReturningErrorMock final : public RouterExecStage {
public:
    RouterStageReturningErrorMock(OperationContext* opCtx, ErrorCodes::Error code)
        : RouterExecStage(opCtx), _code(code) {}

    StatusWith<ClusterQueryResult> next() final {
        return Status(_code, "test-induced status error");
    }

    void kill(OperationContext*) final {}
    bool remotesExhausted() const final {
        return false;
    }

private:
    ErrorCodes::Error _code;
};

/**
 * RouterExecStage that reports fixed remote (data-bearing node) metrics.
 */
class RouterStageRemoteMetricsMock final : public RouterExecStage {
public:
    RouterStageRemoteMetricsMock(OperationContext* opCtx,
                                 query_stats::DataBearingNodeMetrics metrics)
        : RouterExecStage(opCtx), _metrics(metrics) {}

    StatusWith<ClusterQueryResult> next() final {
        return {ClusterQueryResult()};
    }

    void kill(OperationContext*) final {}

    bool remotesExhausted() const final {
        return true;
    }

    bool isEOF() const final {
        return true;
    }

    boost::optional<query_stats::DataBearingNodeMetrics> takeRemoteMetrics() final {
        auto metrics = _metrics;
        _metrics = {};
        return metrics;
    }

private:
    query_stats::DataBearingNodeMetrics _metrics;
};

class ClusterClientCursorImplTest : public ClockSourceMockServiceContextTest {
protected:
    void setUp() override {
        ClockSourceMockServiceContextTest::setUp();
        _opCtx = makeOperationContext();
    }

    ClockSourceMock* useClock() {
        return static_cast<ClockSourceMock*>(getServiceContext()->getPreciseClockSource());
    }

    ServiceContext::UniqueOperationContext _opCtx;
};

TEST_F(ClusterClientCursorImplTest, NumReturnedSoFar) {
    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());
    for (int i = 1; i < 10; ++i) {
        mockStage->queueResult(BSON("a" << i));
    }

    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::move(mockStage),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    ASSERT_EQ(cursor.getNumReturnedSoFar(), 0);

    for (int i = 1; i < 10; ++i) {
        auto result = cursor.next();
        ASSERT(result.isOK());
        ASSERT_BSONOBJ_EQ(*result.getValue().getResult(), BSON("a" << i));
        ASSERT_EQ(cursor.getNumReturnedSoFar(), i);
    }
    // Now check that if nothing is fetched the getNumReturnedSoFar stays the same.
    auto result = cursor.next();
    ASSERT_OK(result.getStatus());
    ASSERT_TRUE(result.getValue().isEOF());
    ASSERT_EQ(cursor.getNumReturnedSoFar(), 9LL);
}

TEST_F(ClusterClientCursorImplTest, ResumeTokenForEndOfTransactionRebuildOnlyMovesForward) {
    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());
    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::move(mockStage),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    auto makeToken = [](Timestamp clusterTime) {
        return ResumeToken(ResumeTokenData{clusterTime,
                                           ResumeTokenData::kDefaultTokenVersion,
                                           0,
                                           boost::none,
                                           Value(Document{{"_id", 0}})})
            .toBSON();
    };

    const auto earlier = makeToken(Timestamp(5, 1));
    const auto later = makeToken(Timestamp(10, 1));
    const auto latest = makeToken(Timestamp(15, 1));

    ASSERT_FALSE(cursor.getChangeStreamState().resumeToken.has_value());

    cursor.getChangeStreamState().advanceResumeToken(later);
    ASSERT_EQ(ResumeToken::parse(later).getData(), *cursor.getChangeStreamState().resumeToken);

    // A token that sorts before the current suppression point is ignored, so a rebuild cannot
    // replay events the consumer already processed.
    cursor.getChangeStreamState().advanceResumeToken(earlier);
    ASSERT_EQ(ResumeToken::parse(later).getData(), *cursor.getChangeStreamState().resumeToken);

    // A token that moves the suppression point forward is accepted.
    cursor.getChangeStreamState().advanceResumeToken(latest);
    ASSERT_EQ(ResumeToken::parse(latest).getData(), *cursor.getChangeStreamState().resumeToken);
}

TEST_F(ClusterClientCursorImplTest, QueueResult) {
    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());
    mockStage->queueResult(BSON("a" << 1));
    mockStage->queueResult(BSON("a" << 4));

    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::move(mockStage),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    auto firstResult = cursor.next();
    ASSERT_OK(firstResult.getStatus());
    ASSERT(firstResult.getValue().getResult());
    ASSERT_BSONOBJ_EQ(*firstResult.getValue().getResult(), BSON("a" << 1));

    cursor.queueResult(BSON("a" << 2));
    cursor.queueResult(BSON("a" << 3));

    auto secondResult = cursor.next();
    ASSERT_OK(secondResult.getStatus());
    ASSERT(secondResult.getValue().getResult());
    ASSERT_BSONOBJ_EQ(*secondResult.getValue().getResult(), BSON("a" << 2));

    auto thirdResult = cursor.next();
    ASSERT_OK(thirdResult.getStatus());
    ASSERT(thirdResult.getValue().getResult());
    ASSERT_BSONOBJ_EQ(*thirdResult.getValue().getResult(), BSON("a" << 3));

    auto fourthResult = cursor.next();
    ASSERT_OK(fourthResult.getStatus());
    ASSERT(fourthResult.getValue().getResult());
    ASSERT_BSONOBJ_EQ(*fourthResult.getValue().getResult(), BSON("a" << 4));

    auto fifthResult = cursor.next();
    ASSERT_OK(fifthResult.getStatus());
    ASSERT(fifthResult.getValue().isEOF());

    ASSERT_EQ(cursor.getNumReturnedSoFar(), 4LL);
}

TEST_F(ClusterClientCursorImplTest, RemotesExhausted) {
    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());
    mockStage->queueResult(BSON("a" << 1));
    mockStage->queueResult(BSON("a" << 2));
    mockStage->markRemotesExhausted();

    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::move(mockStage),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);
    ASSERT_TRUE(cursor.remotesExhausted());

    auto firstResult = cursor.next();
    ASSERT_OK(firstResult.getStatus());
    ASSERT(firstResult.getValue().getResult());
    ASSERT_BSONOBJ_EQ(*firstResult.getValue().getResult(), BSON("a" << 1));
    ASSERT_TRUE(cursor.remotesExhausted());

    auto secondResult = cursor.next();
    ASSERT_OK(secondResult.getStatus());
    ASSERT(secondResult.getValue().getResult());
    ASSERT_BSONOBJ_EQ(*secondResult.getValue().getResult(), BSON("a" << 2));
    ASSERT_TRUE(cursor.remotesExhausted());

    auto thirdResult = cursor.next();
    ASSERT_OK(thirdResult.getStatus());
    ASSERT_TRUE(thirdResult.getValue().isEOF());
    ASSERT_TRUE(cursor.remotesExhausted());

    ASSERT_EQ(cursor.getNumReturnedSoFar(), 2LL);
}

TEST_F(ClusterClientCursorImplTest, RemoteTimeoutPartialResultsDisallowed) {
    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());
    mockStage->queueResult(BSON("a" << 1));
    mockStage->queueError(Status(ErrorCodes::MaxTimeMSExpired, "timeout"));
    mockStage->markRemotesExhausted();

    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::move(mockStage),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);
    ASSERT_TRUE(cursor.remotesExhausted());

    auto firstResult = cursor.next();
    ASSERT_OK(firstResult.getStatus());
    ASSERT(firstResult.getValue().getResult());
    ASSERT_BSONOBJ_EQ(*firstResult.getValue().getResult(), BSON("a" << 1));
    ASSERT_TRUE(cursor.remotesExhausted());

    auto thirdResult = cursor.next();
    ASSERT_EQ(thirdResult.getStatus().code(), ErrorCodes::MaxTimeMSExpired);
    ASSERT_TRUE(cursor.remotesExhausted());
    ASSERT_FALSE(cursor.partialResultsReturned());
    ASSERT_EQ(cursor.getNumReturnedSoFar(), 1LL);
}

TEST_F(ClusterClientCursorImplTest, RemoteTimeoutPartialResultsAllowed) {
    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());
    mockStage->queueResult(BSON("a" << 1));
    mockStage->queueError(Status(ErrorCodes::MaxTimeMSExpired, "timeout"));
    mockStage->markRemotesExhausted();

    auto params =
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient());
    params.isAllowPartialResults = true;

    ClusterClientCursorImpl cursor(
        _opCtx.get(), std::move(mockStage), std::move(params), boost::none);
    ASSERT_TRUE(cursor.remotesExhausted());

    auto firstResult = cursor.next();
    ASSERT_OK(firstResult.getStatus());
    ASSERT(firstResult.getValue().getResult());
    ASSERT_BSONOBJ_EQ(*firstResult.getValue().getResult(), BSON("a" << 1));
    ASSERT_TRUE(cursor.remotesExhausted());

    auto thirdResult = cursor.next();
    ASSERT_EQ(thirdResult.getStatus().code(), ErrorCodes::MaxTimeMSExpired);
    ASSERT_TRUE(cursor.remotesExhausted());
    ASSERT_TRUE(cursor.partialResultsReturned());
    ASSERT_EQ(cursor.getNumReturnedSoFar(), 1LL);
}

TEST_F(ClusterClientCursorImplTest, ForwardsAwaitDataTimeout) {
    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());
    auto mockStagePtr = mockStage.get();
    ASSERT_NOT_OK(mockStage->getAwaitDataTimeout().getStatus());

    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::move(mockStage),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);
    ASSERT_OK(cursor.setAwaitDataTimeout(Milliseconds(789)));

    auto awaitDataTimeout = mockStagePtr->getAwaitDataTimeout();
    ASSERT_OK(awaitDataTimeout.getStatus());
    ASSERT_EQ(789, durationCount<Milliseconds>(awaitDataTimeout.getValue()));
}

TEST_F(ClusterClientCursorImplTest, ChecksForInterrupt) {
    auto mockStage = std::make_unique<RouterStageMock>(nullptr);
    for (int i = 1; i < 2; ++i) {
        mockStage->queueResult(BSON("a" << i));
    }

    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::move(mockStage),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    // Pull one result out of the cursor.
    auto result = cursor.next();
    ASSERT(result.isOK());
    ASSERT_BSONOBJ_EQ(*result.getValue().getResult(), BSON("a" << 1));

    // Now interrupt the opCtx which the cursor is running under.
    {
        std::lock_guard<Client> lk(*_opCtx->getClient());
        _opCtx->markKilled(ErrorCodes::CursorKilled);
    }

    // Now check that a subsequent call to next() will fail.
    result = cursor.next();
    ASSERT_NOT_OK(result.getStatus());
    ASSERT_EQ(result.getStatus(), ErrorCodes::CursorKilled);
}

TEST_F(ClusterClientCursorImplTest, LogicalSessionIdsOnCursors) {
    // Make a cursor with no lsid
    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());
    ClusterClientCursorParams params(NamespaceString::createNamespaceString_forTest("test"),
                                     APIParameters(),
                                     /*readPreference=*/boost::none,
                                     boost::none /* repl::ReadConcernArgs */,
                                     OperationSessionInfoFromClient());
    ClusterClientCursorImpl cursor{
        _opCtx.get(), std::move(mockStage), std::move(params), boost::none};
    ASSERT(!cursor.getLsid());

    // Make a cursor with an lsid
    auto mockStage2 = std::make_unique<RouterStageMock>(_opCtx.get());
    ClusterClientCursorParams params2(NamespaceString::createNamespaceString_forTest("test"),
                                      APIParameters(),
                                      /*readPreference=*/boost::none,
                                      boost::none /* repl::ReadConcernArgs */,
                                      OperationSessionInfoFromClient());
    auto lsid = makeLogicalSessionIdForTest();
    ClusterClientCursorImpl cursor2{_opCtx.get(), std::move(mockStage2), std::move(params2), lsid};
    ASSERT(*(cursor2.getLsid()) == lsid);
}

TEST_F(ClusterClientCursorImplTest, ShouldStoreLSIDIfSetOnOpCtx) {
    std::shared_ptr<executor::TaskExecutor> nullExecutor;

    {
        // Make a cursor with no lsid or txnNumber.
        ClusterClientCursorParams params(NamespaceString::createNamespaceString_forTest("test"),
                                         APIParameters(),
                                         /*readPreference=*/boost::none,
                                         boost::none /* repl::ReadConcernArgs */,
                                         [&] {
                                             if (!_opCtx->getLogicalSessionId())
                                                 return OperationSessionInfoFromClient();
                                             return OperationSessionInfoFromClient{
                                                 *_opCtx->getLogicalSessionId(),
                                                 _opCtx->getTxnNumber()};
                                         }());

        auto cursor = ClusterClientCursorImpl::make(_opCtx.get(), nullExecutor, std::move(params));
        ASSERT_FALSE(cursor->getLsid());
        ASSERT_FALSE(cursor->getTxnNumber());
    }

    const auto lsid = makeLogicalSessionIdForTest();
    _opCtx->setLogicalSessionId(lsid);

    {
        // Make a cursor with an lsid and no txnNumber.
        ClusterClientCursorParams params(NamespaceString::createNamespaceString_forTest("test"),
                                         APIParameters(),
                                         /*readPreference=*/boost::none,
                                         boost::none /* repl::ReadConcernArgs */,
                                         [&] {
                                             if (!_opCtx->getLogicalSessionId())
                                                 return OperationSessionInfoFromClient();
                                             return OperationSessionInfoFromClient{
                                                 *_opCtx->getLogicalSessionId(),
                                                 _opCtx->getTxnNumber()};
                                         }());

        auto cursor = ClusterClientCursorImpl::make(_opCtx.get(), nullExecutor, std::move(params));
        ASSERT_EQ(*cursor->getLsid(), lsid);
        ASSERT_FALSE(cursor->getTxnNumber());
    }

    const TxnNumber txnNumber = 5;
    _opCtx->setTxnNumber(txnNumber);

    {
        // Make a cursor with an lsid and txnNumber.
        ClusterClientCursorParams params(NamespaceString::createNamespaceString_forTest("test"),
                                         APIParameters(),
                                         /*readPreference=*/boost::none,
                                         boost::none /* repl::ReadConcernArgs */,
                                         [&] {
                                             if (!_opCtx->getLogicalSessionId())
                                                 return OperationSessionInfoFromClient();
                                             return OperationSessionInfoFromClient{
                                                 *_opCtx->getLogicalSessionId(),
                                                 _opCtx->getTxnNumber()};
                                         }());

        auto cursor = ClusterClientCursorImpl::make(_opCtx.get(), nullExecutor, std::move(params));
        ASSERT_EQ(*cursor->getLsid(), lsid);
        ASSERT_EQ(*cursor->getTxnNumber(), txnNumber);
    }
}

TEST_F(ClusterClientCursorImplTest, ShouldStoreAPIParameters) {
    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());

    APIParameters apiParams = APIParameters();
    apiParams.setAPIVersion("2");
    apiParams.setAPIStrict(true);
    apiParams.setAPIDeprecationErrors(true);

    ClusterClientCursorParams params(NamespaceString::createNamespaceString_forTest("test"),
                                     apiParams,
                                     /*readPreference=*/boost::none,
                                     boost::none /* repl::ReadConcernArgs */,
                                     OperationSessionInfoFromClient());
    ClusterClientCursorImpl cursor(
        _opCtx.get(), std::move(mockStage), std::move(params), boost::none);

    auto storedAPIParams = cursor.getAPIParameters();
    ASSERT_EQ("2", *storedAPIParams.getAPIVersion());
    ASSERT_TRUE(*storedAPIParams.getAPIStrict());
    ASSERT_TRUE(*storedAPIParams.getAPIDeprecationErrors());
}

TEST_F(ClusterClientCursorImplTest, ShouldStorePinnedIfrContext) {
    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());

    auto& flag = feature_flags::gFeatureFlagReleaseForTest;
    flag.setForServerParameter(true);
    auto ifrContext = IncrementalFeatureRolloutContext::get(_opCtx.get());
    ASSERT(ifrContext->getSavedFlagValue(flag));
    ifrContext->disableFlag(flag);

    ClusterClientCursorParams params(NamespaceString::createNamespaceString_forTest("test"),
                                     APIParameters(),
                                     /*readPreference=*/boost::none,
                                     boost::none /* repl::ReadConcernArgs */,
                                     OperationSessionInfoFromClient());
    ClusterClientCursorImpl cursor(
        _opCtx.get(), std::move(mockStage), std::move(params), boost::none);

    // The cursor pins the flag values from the creating operation, and hands back an independent
    // clone so callers cannot mutate the pinned state.
    auto cloned = cursor.cloneIfrContext();
    ASSERT_NE(ifrContext, cloned);
    ASSERT_FALSE(cloned->getSavedFlagValue(flag));
    ASSERT_NE(cloned, cursor.cloneIfrContext());
}

TEST_F(ClusterClientCursorImplTest, EachGetMoreGetsIndependentIfrContextClone) {
    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());

    auto& pinnedFlag = feature_flags::gFeatureFlagReleaseForTest;
    auto& otherFlag = feature_flags::gFeatureFlagInDevelopmentForTest;
    pinnedFlag.setForServerParameter(true);
    otherFlag.setForServerParameter(true);

    // The originating operation pins 'pinnedFlag' off, as an IFR kickback retry would.
    auto originatingIfrContext = IncrementalFeatureRolloutContext::get(_opCtx.get());
    originatingIfrContext->disableFlag(pinnedFlag);

    ClusterClientCursorParams params(NamespaceString::createNamespaceString_forTest("test"),
                                     APIParameters(),
                                     /*readPreference=*/boost::none,
                                     boost::none /* repl::ReadConcernArgs */,
                                     OperationSessionInfoFromClient());
    ClusterClientCursorImpl cursor(
        _opCtx.get(), std::move(mockStage), std::move(params), boost::none);

    // First getMore: install the cursor's pinned state onto a fresh OperationContext.
    auto firstGetMoreClient = getServiceContext()->getService()->makeClient("getMore1");
    auto firstGetMoreOpCtx = firstGetMoreClient->makeOperationContext();
    auto firstIfrContext = cursor.cloneIfrContext();
    ASSERT_NE(originatingIfrContext, firstIfrContext);
    IncrementalFeatureRolloutContext::set(firstGetMoreOpCtx.get(), firstIfrContext);
    ASSERT_EQ(firstIfrContext, IncrementalFeatureRolloutContext::get(firstGetMoreOpCtx.get()));
    ASSERT_FALSE(firstIfrContext->getSavedFlagValue(pinnedFlag));

    // Mutate the first getMore's context the way its own execution would: disable a flag and
    // memoize the egress serialization by dispatching to a shard.
    const query_tester::MockVersionInfo mockVersionInfo;
    VersionInfoInterface::enable(&mockVersionInfo);
    ON_BLOCK_EXIT([] { VersionInfoInterface::enable(nullptr); });

    firstIfrContext->disableFlag(otherFlag);
    BSONObjBuilder bob;
    firstIfrContext->appendToEgressMetadata(&bob);
    ASSERT(firstIfrContext->hasCachedEgressMetadataForTest());

    // Neither the cursor's own context nor the originating operation's saw those mutations.
    ASSERT(originatingIfrContext->getSavedFlagValue(otherFlag));

    // Second getMore: another distinct clone, still carrying the pinned state and free of the
    // first getMore's mutations and of its cached egress payload, so it can be installed on a new
    // OperationContext.
    auto secondGetMoreClient = getServiceContext()->getService()->makeClient("getMore2");
    auto secondGetMoreOpCtx = secondGetMoreClient->makeOperationContext();
    auto secondIfrContext = cursor.cloneIfrContext();
    ASSERT_NE(firstIfrContext, secondIfrContext);
    ASSERT_FALSE(secondIfrContext->getSavedFlagValue(pinnedFlag));
    ASSERT(secondIfrContext->getSavedFlagValue(otherFlag));
    ASSERT_FALSE(secondIfrContext->hasCachedEgressMetadataForTest());
    IncrementalFeatureRolloutContext::set(secondGetMoreOpCtx.get(), secondIfrContext);
    ASSERT_EQ(secondIfrContext, IncrementalFeatureRolloutContext::get(secondGetMoreOpCtx.get()));
}

TEST_F(ClusterClientCursorImplTest, IsEOF) {
    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());
    RouterStageMock* mockStagePtr = mockStage.get();
    mockStagePtr->queueResult(BSON("a" << 1));

    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::move(mockStage),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    // Stage has a buffered result and remotes are not exhausted.
    ASSERT_FALSE(cursor.isEOF());

    auto result = cursor.next();
    ASSERT_OK(result.getStatus());
    ASSERT_BSONOBJ_EQ(*result.getValue().getResult(), BSON("a" << 1));

    // Stage buffer is empty but remotes are still not exhausted.
    ASSERT_FALSE(cursor.isEOF());

    mockStagePtr->queueResult(BSON("a" << 2));
    mockStagePtr->markRemotesExhausted();
    // Remotes are exhausted, but stage has a buffered results.
    ASSERT_FALSE(cursor.isEOF());

    result = cursor.next();
    ASSERT_OK(result.getStatus());
    ASSERT_BSONOBJ_EQ(*result.getValue().getResult(), BSON("a" << 2));
    // Remotes are exhausted, and stage has no buffered results.
    ASSERT_TRUE(cursor.isEOF());

    cursor.queueResult(BSON("a" << 3));
    // The stage is empty and exhausted, but the cursor itself has a stash.
    ASSERT_FALSE(cursor.isEOF());
    result = cursor.next();
    ASSERT_OK(result.getStatus());
    ASSERT_BSONOBJ_EQ(*result.getValue().getResult(), BSON("a" << 3));
    ASSERT_TRUE(cursor.isEOF());
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamMetricsAreRegisteredAtStartup) {
    // Read the tree without calling a metric factory. This also runs on Windows, where OTel
    // is disabled, and verifies the router's namespace-scope registrations used complete options.
    BSONObjBuilder builder;
    globalMetricTreeSet()[ClusterRole::None].appendTo(builder);
    auto root = builder.obj();
    auto metrics = root.getObjectField("metrics").getObjectField("changeStreams");
    auto cursor = metrics.getObjectField("cursor");
    ASSERT(cursor["totalOpened"].isNumber());
    auto open = cursor.getObjectField("open");
    ASSERT(open["total"].isNumber());
    ASSERT(open["pinned"].isNumber());
    ASSERT(cursor.getObjectField("lifespan")["totalCount"].isNumber());

    auto options = metrics.getObjectField("option").getObjectField("cursor");
    ASSERT(options.getObjectField("batchSize")["totalCount"].isNumber());
    ASSERT(options.getObjectField("maxAwaitTimeMS")["totalCount"].isNumber());
}

TEST_F(ClusterClientCursorImplTest, CheckChangeStreamServerStatusCursorMetrics) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;

    if (!capturer.canReadMetrics()) {
        return;
    }

    // total_opened starts at zero.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsTotalOpened), 0);

    auto makeChangeStreamCursor = [&]() {
        return ClusterClientCursorImpl(
            _opCtx.get(),
            std::make_unique<RouterStageMock>(_opCtx.get()),
            ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                      APIParameters(),
                                      /*readPreference=*/boost::none,
                                      boost::none /* repl::ReadConcernArgs */,
                                      OperationSessionInfoFromClient()),
            boost::none);
    };

    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;

    auto cursor = makeChangeStreamCursor();

    // Opening the cursor increments the total opened count to 1, but does not update the lifespan.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsTotalOpened), 1);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenTotal), 1);

    // Advance the mock clock so the cursor has a measurable lifespan.
    const Milliseconds lifespanMs{200};
    useClock()->advance(lifespanMs);

    // Killing the cursor records its lifespan in the histogram; total_opened remains at 1.
    cursor.kill(_opCtx.get());
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsTotalOpened), 1);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenTotal), 0);

    auto histogram1 = capturer.readInt64Histogram(MetricNames::kChangeStreamCursorsLifespan);
    ASSERT_EQ(histogram1.count, 1);
    ASSERT_EQ(histogram1.sum, durationCount<Milliseconds>(lifespanMs) * 1000);

    // Open a second cursor and check that the total cursor count has been incremented to 2.
    auto cursor2 = makeChangeStreamCursor();

    // Opening the cursor increments the total opened count to 1, but does not update the lifespan.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsTotalOpened), 2);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenTotal), 1);
    histogram1 = capturer.readInt64Histogram(MetricNames::kChangeStreamCursorsLifespan);
    ASSERT_EQ(histogram1.count, 1);

    // Kill second cursor and check the metrics are correctly updated.
    const Milliseconds lifespan2Ms{400};
    useClock()->advance(lifespan2Ms);

    cursor2.kill(_opCtx.get());
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsTotalOpened), 2);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenTotal), 0);

    auto histogram2 = capturer.readInt64Histogram(MetricNames::kChangeStreamCursorsLifespan);
    ASSERT_EQ(histogram2.count, 2);
    // 200 ms + 400 ms = 600 000 µs cumulative.
    ASSERT_EQ(histogram2.sum, 600'000);
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamCursorRebuildDoesNotDoubleCountMetrics) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;

    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsTotalOpened), 0);

    auto makeChangeStreamCursor = [&]() {
        return std::make_unique<ClusterClientCursorImpl>(
            _opCtx.get(),
            std::make_unique<RouterStageMock>(_opCtx.get()),
            ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                      APIParameters(),
                                      /*readPreference=*/boost::none,
                                      boost::none /* repl::ReadConcernArgs */,
                                      OperationSessionInfoFromClient()),
            boost::none);
    };

    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;

    auto original = makeChangeStreamCursor();
    const Date_t originalCreatedDate = original->getCreatedDate();
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsTotalOpened), 1);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenTotal), 1);

    // Simulate a transparent in-place rebuild: capture the original's lifetime metrics, kill it,
    // and construct a replacement under the same cursor id.
    const Milliseconds beforeRebuildMs{100};
    useClock()->advance(beforeRebuildMs);
    auto lifetimeMetrics = original->takeLifetimeMetrics();
    ASSERT_TRUE(lifetimeMetrics.createdDate.has_value());
    ASSERT_EQ(originalCreatedDate, *lifetimeMetrics.createdDate);
    original->kill(_opCtx.get());

    // Killing the original must not record a lifespan: the logical stream is still open.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenTotal), 0);

    // The replacement is created as part of the rebuild, so it is not counted as a new stream.
    change_stream::kEndOfTransactionRebuildState(_opCtx.get()).rebuildInProgress = true;
    auto replacement = makeChangeStreamCursor();
    replacement->addLifetimeMetrics(lifetimeMetrics);

    // 'totalOpened' still reflects the single logical stream, and the open gauge stays balanced.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsTotalOpened), 1);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenTotal), 1);

    // The replacement inherited the original creation date, so its lifespan spans the whole stream.
    ASSERT_EQ(originalCreatedDate, replacement->getCreatedDate());

    const Milliseconds afterRebuildMs{300};
    useClock()->advance(afterRebuildMs);
    replacement->kill(_opCtx.get());

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsTotalOpened), 1);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenTotal), 0);

    // A single lifespan sample is recorded, spanning from the original creation to the final close.
    auto histogram = capturer.readInt64Histogram(MetricNames::kChangeStreamCursorsLifespan);
    ASSERT_EQ(histogram.count, 1);
    ASSERT_EQ(histogram.sum,
              (durationCount<Milliseconds>(beforeRebuildMs) +
               durationCount<Milliseconds>(afterRebuildMs)) *
                  1000);
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamCursorFailedRebuildStillRecordsMetrics) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;

    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsTotalOpened), 0);

    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;

    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());
    const int64_t kNumDocs = 2;
    int64_t expectedBytes = 0;
    for (int64_t i = 1; i <= kNumDocs; ++i) {
        auto doc = BSON("_id" << i);
        expectedBytes += doc.objsize();
        mockStage->queueResult(doc);
    }

    auto cursor = std::make_unique<ClusterClientCursorImpl>(
        _opCtx.get(),
        std::move(mockStage),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);
    const Date_t originalCreatedDate = cursor->getCreatedDate();

    // Pull the documents without reporting them; a failed rebuild must not drop these counters.
    for (int64_t i = 0; i < kNumDocs; ++i) {
        ASSERT_OK(cursor->next().getStatus());
    }

    // The router captures the lifetime metrics then kills the original; since they were moved off
    // it, the kill records no lifespan.
    const Milliseconds beforeRebuildMs{100};
    useClock()->advance(beforeRebuildMs);
    auto lifetimeMetrics = cursor->takeLifetimeMetrics();
    ASSERT_TRUE(lifetimeMetrics.createdDate.has_value());
    ASSERT_EQ(originalCreatedDate, *lifetimeMetrics.createdDate);
    cursor->kill(_opCtx.get());

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenTotal), 0);

    // The rebuild fails, so no replacement exists; recording the orphaned snapshot must still
    // account for the stream's lifespan and unreported read counters.
    const Milliseconds afterFailureMs{250};
    useClock()->advance(afterFailureMs);
    ClusterClientCursorImpl::recordOrphanedLifetimeMetrics(_opCtx.get(), lifetimeMetrics);

    // The logical stream was counted once when opened and is now closed.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsTotalOpened), 1);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenTotal), 0);

    // The lifespan spans from the original creation to the failure, recorded exactly once.
    auto histogram = capturer.readInt64Histogram(MetricNames::kChangeStreamCursorsLifespan);
    ASSERT_EQ(histogram.count, 1);
    ASSERT_EQ(histogram.sum,
              (durationCount<Milliseconds>(beforeRebuildMs) +
               durationCount<Milliseconds>(afterFailureMs)) *
                  1000);

    // The unreported read counters are flushed rather than dropped.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsReturned), kNumDocs);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesReturned),
              expectedBytes);
}

// If a replacement cursor that adopted a discarded attempt's remote metrics is killed before it
// reports them, the adopted metrics must still be recorded rather than dropped.
TEST_F(ClusterClientCursorImplTest, KilledReplacementStillRecordsAdoptedRemoteMetrics) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;

    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsExamined), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesRead), 0);

    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;

    const int64_t kDocsExamined = 17;
    const int64_t kBytesRead = 4096;
    query_stats::DataBearingNodeMetrics remote;
    remote.docsExamined = kDocsExamined;
    remote.bytesRead = kBytesRead;

    auto makeCursor = [&](query_stats::DataBearingNodeMetrics metrics) {
        return std::make_unique<ClusterClientCursorImpl>(
            _opCtx.get(),
            std::make_unique<RouterStageRemoteMetricsMock>(_opCtx.get(), metrics),
            ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                      APIParameters(),
                                      /*readPreference=*/boost::none,
                                      boost::none /* repl::ReadConcernArgs */,
                                      OperationSessionInfoFromClient()),
            boost::none);
    };

    // The original's lifetime metrics, including the batch's uncollected remote metrics, are moved
    // onto the replacement, which is killed before it reports them.
    auto original = makeCursor(remote);
    auto lifetimeMetrics = original->takeLifetimeMetrics();
    ASSERT_TRUE(lifetimeMetrics.remoteMetrics.has_value());
    original->kill(_opCtx.get());

    change_stream::kEndOfTransactionRebuildState(_opCtx.get()).rebuildInProgress = true;
    // The replacement reports no remote metrics of its own, so only the adopted ones are counted.
    auto replacement = makeCursor({});
    replacement->addLifetimeMetrics(lifetimeMetrics);
    replacement->kill(_opCtx.get());

    // The discarded batch's shard-side read work is still reported.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsExamined),
              kDocsExamined);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesRead), kBytesRead);
}

// A replacement cursor also collects remote metrics of its own from the nested aggregate's shard
// cursors; if it is killed before it reports them, those must still be recorded.
TEST_F(ClusterClientCursorImplTest, KilledReplacementStillRecordsItsOwnRemoteMetrics) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;

    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsExamined), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesRead), 0);

    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;

    const int64_t kDocsExamined = 42;
    const int64_t kBytesRead = 8192;
    query_stats::DataBearingNodeMetrics remote;
    remote.docsExamined = kDocsExamined;
    remote.bytesRead = kBytesRead;

    change_stream::kEndOfTransactionRebuildState(_opCtx.get()).rebuildInProgress = true;
    auto replacement = std::make_unique<ClusterClientCursorImpl>(
        _opCtx.get(),
        std::make_unique<RouterStageRemoteMetricsMock>(_opCtx.get(), remote),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    // The replacement is killed before it reports.
    replacement->kill(_opCtx.get());

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsExamined),
              kDocsExamined);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesRead), kBytesRead);
}

// When a rebuild fails with no replacement cursor, the remote metrics collected for the discarded
// batch must still be recorded, not dropped.
TEST_F(ClusterClientCursorImplTest, OrphanedRebuildRecordsRemoteMetrics) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;

    query_stats::DataBearingNodeMetrics remote;
    remote.docsExamined = 5;
    remote.bytesRead = 2048;

    auto cursor = std::make_unique<ClusterClientCursorImpl>(
        _opCtx.get(),
        std::make_unique<RouterStageRemoteMetricsMock>(_opCtx.get(), remote),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    auto lifetimeMetrics = cursor->takeLifetimeMetrics();
    ASSERT_TRUE(lifetimeMetrics.remoteMetrics.has_value());
    cursor->kill(_opCtx.get());

    ClusterClientCursorImpl::recordOrphanedLifetimeMetrics(_opCtx.get(), lifetimeMetrics);

    // The discarded batch's shard-side work is recorded in the throughput counters.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsExamined), 5);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesRead), 2048);

    // And in the getMore's diagnostics (slow-query log).
    ASSERT_EQ(CurOp::get(_opCtx.get())->debug().getAdditiveMetrics().docsExamined.value_or(0), 5);
    ASSERT_EQ(CurOp::get(_opCtx.get())->debug().getAdditiveMetrics().bytesRead.value_or(0), 2048);
}

// When a getMore rebuild discards its replacement without registering it, the replacement must not
// record a lifespan of its own: only the getMore's orphaned-metrics path records it, exactly once.
TEST_F(ClusterClientCursorImplTest, DiscardedRebuildReplacementDoesNotDoubleCountLifespan) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;

    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsTotalOpened), 0);

    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;

    auto makeChangeStreamCursor = [&]() {
        return std::make_unique<ClusterClientCursorImpl>(
            _opCtx.get(),
            std::make_unique<RouterStageMock>(_opCtx.get()),
            ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                      APIParameters(),
                                      /*readPreference=*/boost::none,
                                      boost::none /* repl::ReadConcernArgs */,
                                      OperationSessionInfoFromClient()),
            boost::none);
    };

    // Open the stream and move its lifetime accounting off it, as the router does before a rebuild.
    auto original = makeChangeStreamCursor();
    const Date_t originalCreatedDate = original->getCreatedDate();
    const Milliseconds beforeRebuildMs{100};
    useClock()->advance(beforeRebuildMs);
    auto lifetimeMetrics = original->takeLifetimeMetrics();
    ASSERT_TRUE(lifetimeMetrics.createdDate.has_value());
    ASSERT_EQ(originalCreatedDate, *lifetimeMetrics.createdDate);
    original->kill(_opCtx.get());

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenTotal), 0);

    // The rebuilt stream is exhausted in its first batch, so the replacement is killed without
    // being adopted; the router sets both rebuild flags while the nested rebuild runs.
    change_stream::kEndOfTransactionRebuildState(_opCtx.get()).rebuildInProgress = true;
    change_stream::kEndOfTransactionRebuildState(_opCtx.get()).rebuildInGetMore = true;
    auto replacement = makeChangeStreamCursor();
    replacement->kill(_opCtx.get());

    // The getMore records the moved accounting for the closed-without-a-cursor stream.
    const Milliseconds afterCloseMs{250};
    useClock()->advance(afterCloseMs);
    ClusterClientCursorImpl::recordOrphanedLifetimeMetrics(_opCtx.get(), lifetimeMetrics);

    // Exactly one logical stream was opened, and the open gauge is balanced.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsTotalOpened), 1);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorsOpenTotal), 0);

    // A single lifespan sample is recorded, spanning from the original creation to the getMore.
    auto histogram = capturer.readInt64Histogram(MetricNames::kChangeStreamCursorsLifespan);
    ASSERT_EQ(histogram.count, 1);
    ASSERT_EQ(
        histogram.sum,
        (durationCount<Milliseconds>(beforeRebuildMs) + durationCount<Milliseconds>(afterCloseMs)) *
            1000);
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamRebuildRetainsUnredactedOriginatingCommand) {
    // An encrypted collection's change stream redacts the diagnostic copy of its originating
    // command (the pipeline is stripped), but the rebuild must re-run the full command, so it is
    // retained separately.
    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;
    {
        std::lock_guard<Client> lk(*_opCtx->getClient());
        CurOp::get(_opCtx.get())->setShouldOmitDiagnosticInformation(lk, true);
    }

    const BSONObj command =
        BSON("aggregate" << "test" << "pipeline" << BSON_ARRAY(BSON("$changeStream" << BSONObj()))
                         << "cursor" << BSONObj());
    auto params =
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient());
    params.originatingCommandObj = command;

    auto cursor =
        std::make_unique<ClusterClientCursorImpl>(_opCtx.get(),
                                                  std::make_unique<RouterStageMock>(_opCtx.get()),
                                                  std::move(params),
                                                  boost::none);

    // The diagnostic copy is redacted: the pipeline is gone.
    ASSERT_FALSE(cursor->getOriginatingCommand().hasField("pipeline"));

    // The rebuild copy retains the full command so the stream can be rebuilt.
    ASSERT_BSONOBJ_EQ(command, cursor->getChangeStreamState().originatingCommand);
}

TEST_F(ClusterClientCursorImplTest, NonChangeStreamCursorHasNoRebuildOriginatingCommand) {
    // Non-change-stream cursors never need an end-of-transaction rebuild, so no unredacted copy is
    // retained.
    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = false;

    auto params =
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient());
    params.originatingCommandObj = BSON("find" << "test");

    auto cursor =
        std::make_unique<ClusterClientCursorImpl>(_opCtx.get(),
                                                  std::make_unique<RouterStageMock>(_opCtx.get()),
                                                  std::move(params),
                                                  boost::none);

    ASSERT_TRUE(cursor->getChangeStreamState().originatingCommand.isEmpty());
}

TEST_F(ClusterClientCursorImplTest, ResumeTokenForEndOfTransactionRebuildIsRecordedPerBatch) {
    // The rebuild suppression point is the token the consumer was handed with the previous batch,
    // recorded separately from the merger's live post-batch resume token.
    auto cursor = std::make_unique<ClusterClientCursorImpl>(
        _opCtx.get(),
        std::make_unique<RouterStageMock>(_opCtx.get()),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    // Nothing has been returned yet.
    ASSERT_FALSE(cursor->getChangeStreamState().resumeToken.has_value());

    auto makeToken = [](Timestamp clusterTime) {
        return ResumeToken(ResumeTokenData{clusterTime,
                                           ResumeTokenData::kDefaultTokenVersion,
                                           0,
                                           boost::none,
                                           Value(Document{{"_id", 0}})})
            .toBSON();
    };

    const BSONObj firstToken = makeToken(Timestamp(5, 1));
    cursor->getChangeStreamState().advanceResumeToken(firstToken);
    ASSERT_EQ(ResumeToken::parse(firstToken).getData(),
              *cursor->getChangeStreamState().resumeToken);

    const BSONObj secondToken = makeToken(Timestamp(10, 1));
    cursor->getChangeStreamState().advanceResumeToken(secondToken);
    ASSERT_EQ(ResumeToken::parse(secondToken).getData(),
              *cursor->getChangeStreamState().resumeToken);
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamRebuildSkipsQueryStatsCollection) {
    auto makeCursor = [this]() -> std::unique_ptr<ClusterClientCursor> {
        return std::make_unique<ClusterClientCursorImpl>(
            _opCtx.get(),
            std::make_unique<RouterStageMock>(_opCtx.get()),
            ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                      APIParameters(),
                                      /*readPreference=*/boost::none,
                                      boost::none /* repl::ReadConcernArgs */,
                                      OperationSessionInfoFromClient()),
            boost::none);
    };

    // Normally 'collectQueryStatsMongos' folds the current getMore's additive metrics into the
    // cursor.
    CurOp::get(_opCtx.get())->debug().getAdditiveMetrics().nBatches = 7;
    {
        ClusterClientCursorGuard ccc(_opCtx.get(), makeCursor());
        collectQueryStatsMongos(_opCtx.get(), ccc);
        ASSERT_EQ(7, ccc->getNBatches());
    }

    // A rebuild that happens while opening the stream re-runs the aggregate as the top-level
    // command, so it must still collect query stats.
    change_stream::kEndOfTransactionRebuildState(_opCtx.get()).rebuildInProgress = true;
    {
        ClusterClientCursorGuard ccc(_opCtx.get(), makeCursor());
        collectQueryStatsMongos(_opCtx.get(), ccc);
        ASSERT_EQ(7, ccc->getNBatches());
    }

    // A getMore rebuild runs its internal aggregate nested on the getMore's OperationContext, so it
    // must not collect query stats; the getMore records them once when it completes.
    change_stream::kEndOfTransactionRebuildState(_opCtx.get()).rebuildInGetMore = true;
    {
        ClusterClientCursorGuard ccc(_opCtx.get(), makeCursor());
        collectQueryStatsMongos(_opCtx.get(), ccc);
        ASSERT_EQ(0, ccc->getNBatches());
    }
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamRebuildInGetMoreDoesNotConsumeQueryStatsKey) {
    // The nested aggregate of a getMore rebuild must not register a query stats key, or the
    // replacement cursor would capture it and double count the stream in $queryStats. Suppression
    // happens at registration time, so 'collectQueryStatsMongos' leaves the cursor's key untouched.
    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;

    // Mark remotes exhausted so the guard's destructor does not kill the cursor and write query
    // stats when the scope ends.
    auto makeCursor = [this]() -> std::unique_ptr<ClusterClientCursor> {
        auto stage = std::make_unique<RouterStageMock>(_opCtx.get());
        stage->markRemotesExhausted();
        return std::make_unique<ClusterClientCursorImpl>(
            _opCtx.get(),
            std::move(stage),
            ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                      APIParameters(),
                                      /*readPreference=*/boost::none,
                                      boost::none /* repl::ReadConcernArgs */,
                                      OperationSessionInfoFromClient()),
            boost::none);
    };

    // Sanity: the constructor moves the key off the getMore's OpDebug onto the replacement cursor.
    CurOp::get(_opCtx.get())->debug().getQueryStatsInfo().key =
        std::make_unique<query_stats::MockKey>(_opCtx.get());
    {
        ClusterClientCursorGuard ccc(_opCtx.get(), makeCursor());
        ASSERT_TRUE(ccc->isChangeStreamCursor());
        ASSERT(ccc->takeKey() != nullptr);
    }

    // Under the rebuild flag 'collectQueryStatsMongos' returns early and leaves the key in place,
    // since the nested aggregate never registered one.
    CurOp::get(_opCtx.get())->debug().getQueryStatsInfo().key =
        std::make_unique<query_stats::MockKey>(_opCtx.get());
    change_stream::kEndOfTransactionRebuildState(_opCtx.get()).rebuildInGetMore = true;
    {
        ClusterClientCursorGuard ccc(_opCtx.get(), makeCursor());
        collectQueryStatsMongos(_opCtx.get(), ccc);
        ASSERT(ccc->takeKey() != nullptr);
    }
}

TEST_F(ClusterClientCursorImplTest, RebuildPreservesFirstResponseExecutionTime) {
    auto makeCursor = [this]() -> std::unique_ptr<ClusterClientCursor> {
        return std::make_unique<ClusterClientCursorImpl>(
            _opCtx.get(),
            std::make_unique<RouterStageMock>(_opCtx.get()),
            ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                      APIParameters(),
                                      /*readPreference=*/boost::none,
                                      boost::none /* repl::ReadConcernArgs */,
                                      OperationSessionInfoFromClient()),
            boost::none);
    };

    // The original stream records its initial batch's execution time as its first response time.
    const Microseconds originalFirstResponse{5000};
    auto original = makeCursor();
    OpDebug::AdditiveMetrics originalMetrics;
    originalMetrics.executionTime = originalFirstResponse;
    original->updateMetrics(originalMetrics);

    auto lifetimeMetrics = original->takeLifetimeMetrics();
    ASSERT_TRUE(lifetimeMetrics.firstResponseExecutionTime.has_value());
    ASSERT_EQ(originalFirstResponse, *lifetimeMetrics.firstResponseExecutionTime);

    // The rebuild records its own later execution time; moving the original's metrics onto it must
    // still leave the stream reporting its true first response time.
    auto replacement = makeCursor();
    OpDebug::AdditiveMetrics rebuildMetrics;
    rebuildMetrics.executionTime = Microseconds{9000};
    replacement->updateMetrics(rebuildMetrics);

    replacement->addLifetimeMetrics(lifetimeMetrics);

    auto replacementMetrics = replacement->takeLifetimeMetrics();
    ASSERT_TRUE(replacementMetrics.firstResponseExecutionTime.has_value());
    ASSERT_EQ(originalFirstResponse, *replacementMetrics.firstResponseExecutionTime);
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamCursorThroughputMetrics) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;

    if (!capturer.canReadMetrics()) {
        return;
    }

    // Throughput counters start at zero.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsReturned), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesReturned), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBatchesReturned), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsExamined), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesRead), 0);

    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;

    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());
    const int64_t kNumDocs = 5;
    std::vector<int64_t> docSizes;
    int64_t expectedBytes = 0;
    for (int i = 1; i <= kNumDocs; ++i) {
        auto doc = BSON("_id" << i << "fullDocument" << BSON("a" << i));
        expectedBytes += doc.objsize();
        docSizes.push_back(doc.objsize());
        mockStage->queueResult(doc);
    }

    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::move(mockStage),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    // Deliver the results across two getMore batches: 3 documents, then 2. The throughput counters
    // advance as each batch is returned to the client, not only when the cursor is killed.
    const int64_t kFirstBatchDocs = 3;
    int64_t firstBatchBytes = 0;
    for (int i = 0; i < kFirstBatchDocs; ++i) {
        auto result = cursor.next();
        ASSERT_OK(result.getStatus());
        ASSERT(result.getValue().getResult());
        firstBatchBytes += docSizes[i];
    }
    cursor.recordChangeStreamThroughputMetricsForBatch();

    // The first batch is reflected immediately.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsReturned),
              kFirstBatchDocs);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesReturned),
              firstBatchBytes);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBatchesReturned), 1);
    // No shard-side read work has been folded into the cursor's metrics yet.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsExamined), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesRead), 0);

    // Simulate the read work aggregated from shards (in AsyncResultsMerger) being folded into the
    // cursor's metrics across getMores.
    const int64_t kDocsExamined = 17;
    const int64_t kBytesRead = 4096;
    {
        OpDebug::AdditiveMetrics remoteMetrics;
        remoteMetrics.docsExamined = kDocsExamined;
        remoteMetrics.bytesRead = kBytesRead;
        cursor.updateMetrics(remoteMetrics);
    }

    // Second batch: consume the remaining documents, then EOF.
    for (int i = kFirstBatchDocs; i < kNumDocs; ++i) {
        auto result = cursor.next();
        ASSERT_OK(result.getStatus());
        ASSERT(result.getValue().getResult());
    }
    auto eof = cursor.next();
    ASSERT_OK(eof.getStatus());
    ASSERT_TRUE(eof.getValue().isEOF());
    ASSERT_EQ(cursor.getNumReturnedSoFar(), kNumDocs);
    cursor.recordChangeStreamThroughputMetricsForBatch();

    // Only the second batch's delta is added on top of the first. The shard-side read work folded
    // into the cursor's metrics before this batch is reported incrementally, not deferred to kill.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsReturned), kNumDocs);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesReturned),
              expectedBytes);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBatchesReturned), 2);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsExamined),
              kDocsExamined);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesRead), kBytesRead);

    // Killing the cursor does not re-count throughput that was already recorded per batch.
    cursor.kill(_opCtx.get());
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsReturned), kNumDocs);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesReturned),
              expectedBytes);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBatchesReturned), 2);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsExamined),
              kDocsExamined);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesRead), kBytesRead);
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamCursorStashedDocumentCountedOnceInThroughput) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;

    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsReturned), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesReturned), 0);

    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;

    const auto docA = BSON("_id" << 1 << "fullDocument" << BSON("a" << 1));
    const auto docB = BSON("_id" << 2 << "fullDocument" << BSON("b" << 2));

    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());
    mockStage->queueResult(docA);
    mockStage->queueResult(docB);

    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::move(mockStage),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    // Simulate the production flow where a document does not fit into the current batch: pull docA
    // out of the merge plan, then stash it back via queueResult() (as cluster_find.cpp does). This
    // batch delivers no documents to the client.
    {
        auto result = cursor.next();
        ASSERT_OK(result.getStatus());
        ASSERT_BSONOBJ_EQ(*result.getValue().getResult(), docA);
        cursor.queueResult(*result.getValue().getResult());
    }
    cursor.recordChangeStreamThroughputMetricsForBatch();

    // Nothing was delivered, so no throughput and no batch is recorded for the empty batch.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsReturned), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesReturned), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBatchesReturned), 0);

    // Next batch: re-serve the stashed docA (must NOT be counted a second time), then docB.
    {
        auto result = cursor.next();
        ASSERT_OK(result.getStatus());
        ASSERT_BSONOBJ_EQ(*result.getValue().getResult(), docA);
    }
    {
        auto result = cursor.next();
        ASSERT_OK(result.getStatus());
        ASSERT_BSONOBJ_EQ(*result.getValue().getResult(), docB);
    }
    cursor.recordChangeStreamThroughputMetricsForBatch();

    // docA was produced by next(), stashed, then re-served: it must be counted exactly once. So the
    // stream has returned 2 distinct documents (docA + docB), not 3. Note getNumReturnedSoFar()
    // legitimately reports 3, since it counts every next() that yields a document (including the
    // re-serve) — the throughput counters intentionally diverge from it here.
    ASSERT_EQ(cursor.getNumReturnedSoFar(), 3);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsReturned), 2);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesReturned),
              docA.objsize() + docB.objsize());
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBatchesReturned), 1);

    cursor.kill(_opCtx.get());
}

TEST_F(ClusterClientCursorImplTest, NonChangeStreamCursorDoesNotRecordThroughputMetrics) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;

    if (!capturer.canReadMetrics()) {
        return;
    }

    // isChangeStreamQuery defaults to false — this is not a change stream cursor.
    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());
    for (int i = 1; i <= 5; ++i) {
        mockStage->queueResult(BSON("a" << i));
    }

    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::move(mockStage),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    for (int i = 1; i <= 5; ++i) {
        ASSERT_OK(cursor.next().getStatus());
    }
    // Recording per batch is a no-op for a non-change-stream cursor.
    cursor.recordChangeStreamThroughputMetricsForBatch();
    cursor.kill(_opCtx.get());

    // No change stream throughput should be recorded for a non-change-stream cursor.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsReturned), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesReturned), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBatchesReturned), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsExamined), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesRead), 0);
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamCursorCanBeDisposedEvenIfTimeGoesBackwards) {
    otel::metrics::OtelMetricsCapturer capturer;

    const Date_t createdDate = Date_t::fromMillisSinceEpoch(1000 * 1000);
    const Date_t beforeCreatedDate = Date_t::fromMillisSinceEpoch(1000);

    auto clock = useClock();
    clock->reset(createdDate);

    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;
    auto cursor = ClusterClientCursorImpl(
        _opCtx.get(),
        std::make_unique<RouterStageMock>(_opCtx.get()),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    // Move time backwards.
    clock->reset(beforeCreatedDate);

    // Enable log capture.
    unittest::LogCaptureGuard logs;

    // Kill the cursor. This should not fail.
    cursor.kill(_opCtx.get());

    // Expect 0 massert log messages to be captured about invalid histogram values.
    ASSERT_EQ(0, logs.countBSONContainingSubset(BSON("id" << 23077)));
}

TEST_F(ClusterClientCursorImplTest, UpdateCursorMetricsStoresOptimeForChangeStream) {
    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;
    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::make_unique<RouterStageMock>(_opCtx.get()),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    ChangeStreamCursorMetrics csMetrics;
    csMetrics.setOptime(Timestamp(100, 1));
    cursor.updateMetrics(csMetrics);

    ASSERT(cursor.getChangeStreamMetrics().has_value());
    ASSERT_EQ(Timestamp(100, 1), *cursor.getChangeStreamMetrics()->getOptime());
}

TEST_F(ClusterClientCursorImplTest, UpdateCursorMetricsIgnoredForNonChangeStreamCursor) {
    // isChangeStreamQuery defaults to false — cursor is not a change stream cursor.
    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::make_unique<RouterStageMock>(_opCtx.get()),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    ChangeStreamCursorMetrics csMetrics;
    csMetrics.setOptime(Timestamp(100, 1));
    cursor.updateMetrics(csMetrics);

    ASSERT_FALSE(cursor.getChangeStreamMetrics().has_value());
}

TEST_F(ClusterClientCursorImplTest, UpdateCursorMetricsIgnoresNullOptime) {
    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;
    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::make_unique<RouterStageMock>(_opCtx.get()),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);

    ChangeStreamCursorMetrics csMetrics;  // optime not set (boost::none)
    cursor.updateMetrics(csMetrics);

    ASSERT_FALSE(cursor.getChangeStreamMetrics().has_value());
}

TEST_F(ClusterClientCursorImplTest, LifetimeMetricsCanBeMovedToReplacementCursor) {
    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;

    auto makeCursor = [this]() {
        return std::make_unique<ClusterClientCursorImpl>(
            _opCtx.get(),
            std::make_unique<RouterStageMock>(_opCtx.get()),
            ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                      APIParameters(),
                                      /*readPreference=*/boost::none,
                                      boost::none /* repl::ReadConcernArgs */,
                                      OperationSessionInfoFromClient()),
            boost::none);
    };

    auto mockStage = std::make_unique<RouterStageMock>(_opCtx.get());
    mockStage->queueResult(BSON("a" << 1));
    mockStage->queueResult(BSON("a" << 2));
    auto originalWithResults = std::make_unique<ClusterClientCursorImpl>(
        _opCtx.get(),
        std::move(mockStage),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);
    ASSERT_OK(originalWithResults->next().getStatus());
    ASSERT_OK(originalWithResults->next().getStatus());
    ASSERT_EQ(2, originalWithResults->getNumReturnedSoFar());

    ChangeStreamCursorMetrics csMetrics;
    csMetrics.setOptime(Timestamp(100, 1));
    originalWithResults->updateMetrics(csMetrics);

    OpDebug::AdditiveMetrics remoteMetrics;
    remoteMetrics.nBatches = 3;
    remoteMetrics.docsExamined = 17;
    remoteMetrics.bytesRead = 4096;
    originalWithResults->updateMetrics(remoteMetrics);
    ASSERT_EQ(3, originalWithResults->getNBatches());

    auto lifetimeMetrics = originalWithResults->takeLifetimeMetrics();

    // The transfer is destructive: the original cursor is left with empty metrics.
    ASSERT_EQ(0, originalWithResults->getNumReturnedSoFar());
    ASSERT_EQ(0, originalWithResults->getNBatches());
    ASSERT_FALSE(originalWithResults->getChangeStreamMetrics().has_value());

    // A replacement cursor adopts the original's accounting instead of starting from zero.
    auto replacement = makeCursor();
    ASSERT_EQ(0, replacement->getNumReturnedSoFar());
    ASSERT_EQ(0, replacement->getNBatches());
    ASSERT_FALSE(replacement->getChangeStreamMetrics().has_value());

    replacement->addLifetimeMetrics(lifetimeMetrics);
    ASSERT_EQ(2, replacement->getNumReturnedSoFar());
    ASSERT_EQ(3, replacement->getNBatches());
    ASSERT(replacement->getChangeStreamMetrics().has_value());
    ASSERT_EQ(Timestamp(100, 1), *replacement->getChangeStreamMetrics()->getOptime());
}

// A rebuild kills the old cursor before its uncollected remote metrics reach the getMore's
// accounting, so they must be carried to the replacement or the discarded batch's shard-side work
// is dropped from query stats.
TEST_F(ClusterClientCursorImplTest, RebuildCarriesRemoteMetricsToReplacementCursor) {
    query_stats::DataBearingNodeMetrics remote;
    remote.keysExamined = 7;
    remote.docsExamined = 42;
    remote.bytesRead = 4096;

    auto makeParams = [] {
        return ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                         APIParameters(),
                                         /*readPreference=*/boost::none,
                                         boost::none /* repl::ReadConcernArgs */,
                                         OperationSessionInfoFromClient());
    };

    auto original = std::make_unique<ClusterClientCursorImpl>(
        _opCtx.get(),
        std::make_unique<RouterStageRemoteMetricsMock>(_opCtx.get(), remote),
        makeParams(),
        boost::none);

    // The getMore pulled a batch (accumulating the shards' metrics) and is about to rebuild.
    auto lifetimeMetrics = original->takeLifetimeMetrics();
    ASSERT(lifetimeMetrics.remoteMetrics.has_value());
    ASSERT_EQ(42u, lifetimeMetrics.remoteMetrics->docsExamined);

    // A replacement cursor adopts the replaced cursor's uncollected remote metrics.
    auto replacement = std::make_unique<ClusterClientCursorImpl>(
        _opCtx.get(), std::make_unique<RouterStageMock>(_opCtx.get()), makeParams(), boost::none);
    replacement->addLifetimeMetrics(lifetimeMetrics);

    auto taken = replacement->takeRemoteMetrics();
    ASSERT(taken.has_value());
    ASSERT_EQ(7u, taken->keysExamined);
    ASSERT_EQ(42u, taken->docsExamined);
    ASSERT_EQ(4096u, taken->bytesRead);

    // Taking them is destructive, so they are not double counted on the next getMore.
    ASSERT_FALSE(replacement->takeRemoteMetrics().has_value());
}

// A rebuild discards the batch the getMore was building and re-fetches its events from the
// consumer's resume position, so the discarded batch's accounting must not be carried onto the
// replacement on top of the re-fetched events.
TEST_F(ClusterClientCursorImplTest, ChangeStreamRebuildDoesNotDoubleCountDiscardedBatch) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;

    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsReturned), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesReturned), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBatchesReturned), 0);

    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;

    auto makeStage = [this](int firstId, int count) {
        auto stage = std::make_unique<RouterStageMock>(_opCtx.get());
        for (int i = firstId; i < firstId + count; ++i) {
            stage->queueResult(BSON("_id" << i));
        }
        return stage;
    };
    auto makeCursor = [this](std::unique_ptr<RouterStageMock> stage) {
        return std::make_unique<ClusterClientCursorImpl>(
            _opCtx.get(),
            std::move(stage),
            ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                      APIParameters(),
                                      /*readPreference=*/boost::none,
                                      boost::none /* repl::ReadConcernArgs */,
                                      OperationSessionInfoFromClient()),
            boost::none);
    };

    int64_t deliveredBytes = 0;
    auto pull = [&](ClusterClientCursorImpl& cursor, int count, bool delivered) {
        for (int i = 0; i < count; ++i) {
            auto result = cursor.next();
            ASSERT_OK(result.getStatus());
            ASSERT(result.getValue().getResult());
            if (delivered) {
                deliveredBytes += result.getValue().getResult()->objsize();
            }
        }
    };

    // Deliver a first batch of two documents (ids 1, 2) to the client.
    auto original = makeCursor(makeStage(1, 5));
    pull(*original, 2, /*delivered=*/true);
    original->recordChangeStreamThroughputMetricsForBatch();
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsReturned), 2);

    // Pull two more documents (ids 3, 4) into an in-progress batch that the rebuild will discard.
    pull(*original, 2, /*delivered=*/false);

    // Simulate the rebuild: discard the in-progress batch, then move the cursor's lifetime
    // accounting onto a replacement that re-fetches from the resume position.
    original->discardInProgressBatchMetrics();
    auto lifetimeMetrics = original->takeLifetimeMetrics();
    original->kill(_opCtx.get());

    auto replacement = makeCursor(makeStage(3, 3));
    replacement->addLifetimeMetrics(lifetimeMetrics);

    // The replacement re-fetches the discarded events (ids 3, 4) plus one more (id 5).
    pull(*replacement, 3, /*delivered=*/true);
    replacement->recordChangeStreamThroughputMetricsForBatch();

    // The stream delivered five documents in total; the two discarded events must be counted once.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorDocsReturned), 5);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBytesReturned),
              deliveredBytes);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamCursorBatchesReturned), 2);
    ASSERT_EQ(replacement->getNumReturnedSoFar(), 5);

    replacement->kill(_opCtx.get());
}

// A rebuild must carry '_lastReportedNumReturnedSoFar' to the replacement cursor, or a second
// rebuild in the same getMore would roll 'nDocsReturned' back to zero for the stream's life.
TEST_F(ClusterClientCursorImplTest, RebuildCarriesLastReportedNumReturnedSoFar) {
    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;

    auto makeStage = [this](int firstId, int count) {
        auto stage = std::make_unique<RouterStageMock>(_opCtx.get());
        for (int i = firstId; i < firstId + count; ++i) {
            stage->queueResult(BSON("_id" << i));
        }
        return stage;
    };
    auto makeCursor = [this](std::unique_ptr<RouterStageMock> stage) {
        return std::make_unique<ClusterClientCursorImpl>(
            _opCtx.get(),
            std::move(stage),
            ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                      APIParameters(),
                                      /*readPreference=*/boost::none,
                                      boost::none /* repl::ReadConcernArgs */,
                                      OperationSessionInfoFromClient()),
            boost::none);
    };
    auto pull = [&](ClusterClientCursorImpl& cursor, int count) {
        for (int i = 0; i < count; ++i) {
            ASSERT_OK(cursor.next().getStatus());
        }
    };

    // Deliver a first batch of two documents (ids 1, 2) to the client.
    auto original = makeCursor(makeStage(1, 6));
    pull(*original, 2);
    original->recordChangeStreamThroughputMetricsForBatch();

    // Pull two more documents (ids 3, 4) into an in-progress batch, then rebuild.
    pull(*original, 2);
    original->discardInProgressBatchMetrics();
    auto firstMetrics = original->takeLifetimeMetrics();
    original->kill(_opCtx.get());

    auto replacement = makeCursor(makeStage(3, 4));
    replacement->addLifetimeMetrics(firstMetrics);
    ASSERT_EQ(2, replacement->getNumReturnedSoFar());

    // Pull one more document, then rebuild again before any batch is reported: the rollback must
    // restore the two already-delivered documents, not zero.
    pull(*replacement, 1);
    replacement->discardInProgressBatchMetrics();
    ASSERT_EQ(2, replacement->getNumReturnedSoFar());

    auto secondMetrics = replacement->takeLifetimeMetrics();
    replacement->kill(_opCtx.get());

    // The count is still carried to the next replacement.
    auto finalReplacement = makeCursor(makeStage(3, 4));
    finalReplacement->addLifetimeMetrics(secondMetrics);
    ASSERT_EQ(2, finalReplacement->getNumReturnedSoFar());

    finalReplacement->kill(_opCtx.get());
}

// A rebuild must not make the returned-document counter diverge from the no-rebuild path when an
// event was held back because a batch was full: 'nDocsReturned' counts every next() that yields a
// document, so the rebuild's re-fetch must land on the same value as the re-serve.
TEST_F(ClusterClientCursorImplTest, ChangeStreamRebuildMatchesNoRebuildCountForHeldBackEvent) {
    CurOp::get(_opCtx.get())->debug().isChangeStreamQuery = true;

    auto makeStage = [this](int firstId, int count) {
        auto stage = std::make_unique<RouterStageMock>(_opCtx.get());
        for (int i = firstId; i < firstId + count; ++i) {
            stage->queueResult(BSON("_id" << i));
        }
        return stage;
    };
    auto makeCursor = [this](std::unique_ptr<RouterStageMock> stage) {
        return std::make_unique<ClusterClientCursorImpl>(
            _opCtx.get(),
            std::move(stage),
            ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                      APIParameters(),
                                      /*readPreference=*/boost::none,
                                      boost::none /* repl::ReadConcernArgs */,
                                      OperationSessionInfoFromClient()),
            boost::none);
    };
    auto pull = [&](ClusterClientCursorImpl& cursor, int count) {
        for (int i = 0; i < count; ++i) {
            auto result = cursor.next();
            ASSERT_OK(result.getStatus());
            ASSERT(result.getValue().getResult());
        }
    };

    // Batch 1: deliver ids 1, 2; id 3 is pulled then held back (stashed).
    auto original = makeCursor(makeStage(1, 5));
    pull(*original, 2);
    {
        auto held = original->next();
        ASSERT_BSONOBJ_EQ(*held.getValue().getResult(), BSON("_id" << 3));
        original->queueResult(*held.getValue().getResult());
    }
    original->recordChangeStreamThroughputMetricsForBatch();

    // Batch 2: re-serve id 3 from the stash, pull id 4, then rebuild.
    pull(*original, 1);
    pull(*original, 1);
    original->discardInProgressBatchMetrics();
    auto lifetimeMetrics = original->takeLifetimeMetrics();
    original->kill(_opCtx.get());

    auto replacement = makeCursor(makeStage(3, 3));
    replacement->addLifetimeMetrics(lifetimeMetrics);
    pull(*replacement, 3);
    replacement->recordChangeStreamThroughputMetricsForBatch();

    // Distinct docs delivered: 1, 2, 3, 4, 5. The count is 6: held-back id 3 is counted when pulled
    // and again when re-fetched, mirroring the pull + re-serve count without a rebuild.
    ASSERT_EQ(replacement->getNumReturnedSoFar(), 6);
    replacement->kill(_opCtx.get());

    // Control: the same delivery sequence without a rebuild; the held-back id 3 is counted when
    // pulled and again when re-served, so the total matches.
    auto control = makeCursor(makeStage(1, 5));
    pull(*control, 2);
    {
        auto held = control->next();
        ASSERT_BSONOBJ_EQ(*held.getValue().getResult(), BSON("_id" << 3));
        control->queueResult(*held.getValue().getResult());
    }
    control->recordChangeStreamThroughputMetricsForBatch();
    pull(*control, 3);
    ASSERT_EQ(control->getNumReturnedSoFar(), 6);
    control->kill(_opCtx.get());
}

// Helper used by change stream error counter tests.
// Sets isChangeStreamQuery = true and constructs a cursor backed by a stage that throws 'code'.
// The caller owns the cursor.
ClusterClientCursorImpl makeThrowingChangeStreamCursor(OperationContext* opCtx,
                                                       ErrorCodes::Error code) {
    CurOp::get(opCtx)->debug().isChangeStreamQuery = true;
    return ClusterClientCursorImpl(
        opCtx,
        std::make_unique<RouterStageThrowingMock>(opCtx, code),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamNonRetriableHistoryLostCounterIncrements) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableHistoryLost), 0);

    auto cursor = makeThrowingChangeStreamCursor(_opCtx.get(), ErrorCodes::ChangeStreamHistoryLost);
    ASSERT_THROWS_CODE(cursor.next(), DBException, ErrorCodes::ChangeStreamHistoryLost);

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableHistoryLost), 1);
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamNonRetriableFatalErrorCounterIncrements) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableFatalError), 0);

    auto cursor = makeThrowingChangeStreamCursor(_opCtx.get(), ErrorCodes::ChangeStreamFatalError);
    ASSERT_THROWS_CODE(cursor.next(), DBException, ErrorCodes::ChangeStreamFatalError);

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableFatalError), 1);
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamNonRetriableBsonObjectTooLargeCounterIncrements) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(
        capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableBsonObjectTooLarge),
        0);

    auto cursor = makeThrowingChangeStreamCursor(_opCtx.get(), ErrorCodes::BSONObjectTooLarge);
    ASSERT_THROWS_CODE(cursor.next(), DBException, ErrorCodes::BSONObjectTooLarge);

    ASSERT_EQ(
        capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableBsonObjectTooLarge),
        1);
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamNonRetriableOtherCounterIncrements) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableOther), 0);

    // BadValue is a non-retriable error that is not a named change stream error.
    auto cursor = makeThrowingChangeStreamCursor(_opCtx.get(), ErrorCodes::BadValue);
    ASSERT_THROWS_CODE(cursor.next(), DBException, ErrorCodes::BadValue);

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableOther), 1);
}

TEST_F(ClusterClientCursorImplTest,
       ChangeStreamRetriableInterruptedDueToReplStateChangeCounterIncrements) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(
                  MetricNames::kChangeStreamErrorRetriableInterruptedDueToReplStateChange),
              0);

    auto cursor =
        makeThrowingChangeStreamCursor(_opCtx.get(), ErrorCodes::InterruptedDueToReplStateChange);
    ASSERT_THROWS_CODE(cursor.next(), DBException, ErrorCodes::InterruptedDueToReplStateChange);

    ASSERT_EQ(capturer.readInt64Counter(
                  MetricNames::kChangeStreamErrorRetriableInterruptedDueToReplStateChange),
              1);
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamRetriableOtherCounterIncrements) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorRetriableOther), 0);

    // NetworkTimeout is a retriable error but not a named change stream error.
    auto cursor = makeThrowingChangeStreamCursor(_opCtx.get(), ErrorCodes::NetworkTimeout);
    ASSERT_THROWS_CODE(cursor.next(), DBException, ErrorCodes::NetworkTimeout);

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorRetriableOther), 1);
}

TEST_F(ClusterClientCursorImplTest, NonChangeStreamCursorDoesNotIncrementErrorCounters) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    // isChangeStreamQuery is false by default — do NOT set it.
    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::make_unique<RouterStageThrowingMock>(_opCtx.get(), ErrorCodes::BadValue),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  boost::none,
                                  boost::none,
                                  OperationSessionInfoFromClient()),
        boost::none);

    ASSERT_THROWS_CODE(cursor.next(), DBException, ErrorCodes::BadValue);

    // No counter should have incremented.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableOther), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorRetriableOther), 0);
}

// --- Lifecycle event exclusion tests ---
// CloseChangeStream and ChangeStreamInvalidated are normal cursor lifecycle transitions,
// not errors. They must not increment any error counter.

TEST_F(ClusterClientCursorImplTest, CloseChangeStreamDoesNotIncrementErrorCounters) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    const int64_t beforeNonRetriableOther =
        capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableOther);
    const int64_t beforeRetriableOther =
        capturer.readInt64Counter(MetricNames::kChangeStreamErrorRetriableOther);

    auto cursor = makeThrowingChangeStreamCursor(_opCtx.get(), ErrorCodes::CloseChangeStream);
    ASSERT_THROWS_CODE(cursor.next(), DBException, ErrorCodes::CloseChangeStream);

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableOther),
              beforeNonRetriableOther);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorRetriableOther),
              beforeRetriableOther);
}

// ChangeStreamInvalidated is not tested here because it requires ChangeStreamInvalidationInfo
// extra data; constructing a Status without it is a fatal error in debug builds. In production
// this exception is always thrown with proper extra info from the pipeline stages.

// =============================================================================
// Status-path tests (the production path)
//
// In production, shard errors return to mongos via AsyncResultsMerger as non-OK StatusWith
// values — they are NOT thrown as exceptions. The tests above exercise the exception path
// (defense-in-depth). The tests below exercise the StatusWith path via
// RouterStageReturningErrorMock, which mirrors what AsyncResultsMerger::nextReady() does.
// =============================================================================

// Helper: like makeThrowingChangeStreamCursor but backed by a stage that returns a non-OK Status.
ClusterClientCursorImpl makeReturningErrorChangeStreamCursor(OperationContext* opCtx,
                                                             ErrorCodes::Error code) {
    CurOp::get(opCtx)->debug().isChangeStreamQuery = true;
    return ClusterClientCursorImpl(
        opCtx,
        std::make_unique<RouterStageReturningErrorMock>(opCtx, code),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  /*readPreference=*/boost::none,
                                  boost::none /* repl::ReadConcernArgs */,
                                  OperationSessionInfoFromClient()),
        boost::none);
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamHistoryLostViaStatusCounterIncrements) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableHistoryLost), 0);

    auto cursor =
        makeReturningErrorChangeStreamCursor(_opCtx.get(), ErrorCodes::ChangeStreamHistoryLost);
    ASSERT_NOT_OK(cursor.next());

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableHistoryLost), 1);
}

TEST_F(ClusterClientCursorImplTest, ChangeStreamRetriableOtherViaStatusCounterIncrements) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorRetriableOther), 0);

    // NetworkTimeout is a retriable error not in the named switch cases.
    auto cursor = makeReturningErrorChangeStreamCursor(_opCtx.get(), ErrorCodes::NetworkTimeout);
    ASSERT_NOT_OK(cursor.next());

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorRetriableOther), 1);
}

TEST_F(ClusterClientCursorImplTest, CloseChangeStreamViaStatusDoesNotIncrementErrorCounters) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    const int64_t beforeNonRetriableOther =
        capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableOther);
    const int64_t beforeRetriableOther =
        capturer.readInt64Counter(MetricNames::kChangeStreamErrorRetriableOther);

    auto cursor = makeReturningErrorChangeStreamCursor(_opCtx.get(), ErrorCodes::CloseChangeStream);
    ASSERT_NOT_OK(cursor.next());

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableOther),
              beforeNonRetriableOther);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorRetriableOther),
              beforeRetriableOther);
}

// ChangeStreamInvalidated via Status is not tested here because constructing
// Status(ChangeStreamInvalidated, ...) without ChangeStreamInvalidationInfo is fatal in debug
// builds. In production this always propagates with proper extra info from the ARM.

TEST_F(ClusterClientCursorImplTest, NonChangeStreamCursorViaStatusDoesNotIncrementErrorCounters) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    // isChangeStreamQuery is false by default — do NOT set it.
    ClusterClientCursorImpl cursor(
        _opCtx.get(),
        std::make_unique<RouterStageReturningErrorMock>(_opCtx.get(), ErrorCodes::BadValue),
        ClusterClientCursorParams(NamespaceString::createNamespaceString_forTest("unused"),
                                  APIParameters(),
                                  boost::none,
                                  boost::none,
                                  OperationSessionInfoFromClient()),
        boost::none);

    ASSERT_NOT_OK(cursor.next());

    // No counter should have incremented.
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableOther), 0);
    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorRetriableOther), 0);
}

// --- MaxTimeMSExpired exclusion tests ---
// MaxTimeMSExpired is a routine awaitData getMore timeout that the ARM surfaces as a non-OK
// Status. It is already tracked via _maxTimeMSExpired and must not pollute error counters.

TEST_F(ClusterClientCursorImplTest, MaxTimeMSExpiredViaStatusDoesNotIncrementErrorCounters) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    const int64_t beforeNonRetriableOther =
        capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableOther);

    auto cursor = makeReturningErrorChangeStreamCursor(_opCtx.get(), ErrorCodes::MaxTimeMSExpired);
    ASSERT_NOT_OK(cursor.next());

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableOther),
              beforeNonRetriableOther);
}

TEST_F(ClusterClientCursorImplTest, MaxTimeMSExpiredViaExceptionDoesNotIncrementErrorCounters) {
    otel::metrics::OtelMetricsCapturer capturer;
    using otel::metrics::MetricNames;
    if (!capturer.canReadMetrics()) {
        return;
    }

    const int64_t beforeNonRetriableOther =
        capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableOther);

    auto cursor = makeThrowingChangeStreamCursor(_opCtx.get(), ErrorCodes::MaxTimeMSExpired);
    ASSERT_THROWS_CODE(cursor.next(), DBException, ErrorCodes::MaxTimeMSExpired);

    ASSERT_EQ(capturer.readInt64Counter(MetricNames::kChangeStreamErrorNonRetriableOther),
              beforeNonRetriableOther);
}

}  // namespace
}  // namespace mongo
