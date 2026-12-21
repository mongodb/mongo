// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/json.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/change_stream_constants.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/query/client_cursor/cursor_id.h"
#include "mongo/db/query/client_cursor/cursor_response.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/query_request_helper.h"
#include "mongo/db/query/tailable_mode_gen.h"
#include "mongo/db/service_context.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/sharding_environment/sharding_mongos_test_fixture.h"
#include "mongo/executor/network_interface_mock.h"
#include "mongo/executor/remote_command_request.h"
#include "mongo/executor/remote_command_response.h"
#include "mongo/executor/task_executor.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/atomic.h"
#include "mongo/rpc/op_msg.h"
#include "mongo/s/query/exec/async_results_merger.h"
#include "mongo/s/query/exec/async_results_merger_params_gen.h"
#include "mongo/s/query/exec/next_high_watermark_determining_strategy.h"
#include "mongo/s/query/exec/shard_tag.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/clock_source_mock.h"
#include "mongo/util/duration.h"
#include "mongo/util/modules.h"
#include "mongo/util/net/hostandport.h"
#include "mongo/util/str.h"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>

#ifndef MONGO_LOGV2_DEFAULT_COMPONENT
#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest
#endif

namespace mongo {

/**
 * Test fixture which is useful to both the tests for AsyncResultsMerger and BlockingResultsMerger.
 */
class ResultsMergerTestFixture : public ShardingTestFixture {
public:
    static const HostAndPort kTestConfigShardHost;
    static const std::vector<ShardId> kTestShardIds;
    static const std::vector<HostAndPort> kTestShardHosts;

    static const NamespaceString kTestNss;

    ResultsMergerTestFixture() = default;

    boost::optional<ClusterRole> getClusterRoleOverride() const override {
        return ClusterRole{ClusterRole::RouterServer};
    }

    void setUp() override;

    static BSONObj makePostBatchResumeToken(Timestamp clusterTime) {
        auto pbrt =
            ResumeToken::makeHighWaterMarkToken(clusterTime, ResumeTokenData::kDefaultTokenVersion)
                .toDocument()
                .toBson();
        invariant(pbrt.firstElement().type() == BSONType::string);
        return pbrt;
    }

    static AsyncResultsMergerParams buildARMParamsForChangeStream() {
        const NamespaceString kTestNss =
            NamespaceString::createNamespaceString_forTest("testdb.testcoll");

        AsyncResultsMergerParams params;

        params.setNss(kTestNss);
        params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
        params.setCompareWholeSortKey(false);
        params.setSort(change_stream_constants::kSortSpec);

        return params;
    }

protected:
    std::shared_ptr<AsyncResultsMerger> buildARM(AsyncResultsMergerParams params,
                                                 bool recognizeControlEvents = false) {
        NextHighWaterMarkDeterminingStrategyPtr nextHighWaterMarkDeterminingStrategy;
        if (params.getTailableMode().value_or(TailableModeEnum::kNormal) ==
            TailableModeEnum::kTailableAndAwaitData) {
            nextHighWaterMarkDeterminingStrategy =
                NextHighWaterMarkDeterminingStrategyFactory::createForChangeStream(
                    params.getCompareWholeSortKey(), recognizeControlEvents);
        }

        auto arm = AsyncResultsMerger::create(operationContext(), executor(), std::move(params));
        if (nextHighWaterMarkDeterminingStrategy) {
            arm->setNextHighWaterMarkDeterminingStrategy(
                std::move(nextHighWaterMarkDeterminingStrategy));
        }
        return arm;
    }

    /**
     * Builds a change stream AsyncResultsMerger whose remotes start with the given PBRTs.
     */
    std::shared_ptr<AsyncResultsMerger> buildARMWithInitialPromises(
        const std::vector<BSONObj>& initialPromises, bool recognizeControlEvents = false) {
        auto params = buildARMParamsForChangeStream();
        std::vector<RemoteCursor> cursors;
        for (std::size_t i = 0; i < initialPromises.size(); ++i) {
            cursors.push_back(makeRemoteCursor(
                kTestShardIds[i],
                kTestShardHosts[i],
                CursorResponse(kTestNss, i + 1, {}, boost::none, initialPromises[i])));
        }
        params.setRemotes(std::move(cursors));
        return buildARM(std::move(params), recognizeControlEvents);
    }

    /**
     * Schedules an empty getMore response carrying 'pbrt' for the first remote of 'arm'.
     */
    void advanceWithPbrt(const std::shared_ptr<AsyncResultsMerger>& arm, const BSONObj& pbrt) {
        auto readyEvent = unittest::assertGet(arm->nextEvent());
        scheduleNetworkResponse(
            CursorResponse(kTestNss, CursorId(1), std::vector<BSONObj>{}, boost::none, pbrt));
        ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    }

    /**
     * Constructs an AsyncResultsMergerParams object with the given vector of existing cursors.
     *
     * If 'findCmd' is not set, the default AsyncResultsMergerParams are used. Otherwise, the
     * 'findCmd' is used to construct the AsyncResultsMergerParams.
     *
     * 'findCmd' should not have a 'batchSize', since the find's batchSize is used just in the
     * initial find. The getMore 'batchSize' can be passed in through 'getMoreBatchSize.'
     */
    AsyncResultsMergerParams makeARMParamsFromExistingCursors(
        std::vector<RemoteCursor> remoteCursors,
        boost::optional<BSONObj> findCmd = boost::none,
        boost::optional<std::int64_t> getMoreBatchSize = boost::none) {
        AsyncResultsMergerParams params;
        params.setNss(kTestNss);
        params.setRemotes(std::move(remoteCursors));

        if (findCmd) {
            // If there is no '$db', append it.
            auto cmd =
                OpMsgRequestBuilder::create(auth::ValidatedTenancyScope::get(operationContext()),
                                            kTestNss.dbName(),
                                            *findCmd)
                    .body;
            const auto findCommand =
                query_request_helper::makeFromFindCommandForTests(cmd, kTestNss);
            if (!findCommand->getSort().isEmpty()) {
                params.setSort(findCommand->getSort().getOwned());
            }

            if (getMoreBatchSize) {
                params.setBatchSize(getMoreBatchSize);
            } else {
                params.setBatchSize(findCommand->getBatchSize()
                                        ? boost::optional<std::int64_t>(static_cast<std::int64_t>(
                                              *findCommand->getBatchSize()))
                                        : boost::none);
            }
            params.setTailableMode(query_request_helper::getTailableMode(*findCommand));
            params.setAllowPartialResults(findCommand->getAllowPartialResults());
        }

        if (auto lsid = operationContext()->getLogicalSessionId()) {
            OperationSessionInfoFromClient sessionInfo([&] {
                LogicalSessionFromClient lsidFromClient(lsid->getId());
                lsidFromClient.setUid(lsid->getUid());
                return lsidFromClient;
            }());
            sessionInfo.setTxnNumber(operationContext()->getTxnNumber());
            params.setOperationSessionInfo(sessionInfo);
        }
        return params;
    }

    /**
     * Constructs an ARM with the given vector of existing cursors.
     *
     * If 'findCmd' is not set, the default AsyncResultsMergerParams are used.
     * Otherwise, the 'findCmd' is used to construct the AsyncResultsMergerParams.
     *
     * 'findCmd' should not have a 'batchSize', since the find's batchSize is used just in the
     * initial find. The getMore 'batchSize' can be passed in through 'getMoreBatchSize.'
     */
    std::shared_ptr<AsyncResultsMerger> makeARMFromExistingCursors(
        std::vector<RemoteCursor> remoteCursors,
        boost::optional<BSONObj> findCmd = boost::none,
        boost::optional<std::int64_t> getMoreBatchSize = boost::none) {

        return buildARM(
            makeARMParamsFromExistingCursors(std::move(remoteCursors), findCmd, getMoreBatchSize),
            /*recognizeControlEvents=*/false);
    }

    /**
     * Runs tests for the ARM's high water mark, which is set initially and then updated from
     * multiple responses.
     */
    void runHighWaterMarkTest(bool recognizeControlEvents) {
        // Create an AsyncResultsMerger without any remote cursors.
        auto arm = buildARM(buildARMParamsForChangeStream(), recognizeControlEvents);
        ASSERT_EQ(0, arm->getNumRemotes());

        // No high water mark set initially.
        ASSERT_BSONOBJ_EQ(BSONObj(), arm->getHighWaterMark());

        // Inject a high water mark.
        auto highWaterMark = makePostBatchResumeToken(Timestamp(42, 1));

        arm->setHighWaterMark(highWaterMark);

        ASSERT_BSONOBJ_EQ(highWaterMark, arm->getHighWaterMark());

        // Add a remote cursor.
        auto pbrt = makePostBatchResumeToken(Timestamp(42, 2));
        std::vector<RemoteCursor> cursors;
        cursors.push_back(makeRemoteCursor(kTestShardIds[0],
                                           kTestShardHosts[0],
                                           CursorResponse(kTestNss, 1, {}, boost::none, pbrt)));
        arm->addNewShardCursors(std::move(cursors), ShardTag::kDefault);

        // Expect PBRT from the first batch, and not the original high water mark.
        ASSERT_BSONOBJ_EQ(pbrt, arm->getHighWaterMark());

        auto readyEvent = unittest::assertGet(arm->nextEvent());

        // Deliver response with an updated PBRT.
        BSONObj oldPBRT = pbrt;
        std::vector<CursorResponse> responses;
        pbrt = makePostBatchResumeToken(Timestamp(42, 3));
        BSONObj doc = BSON("_id" << pbrt << "$sortKey" << BSON_ARRAY(pbrt) << "value" << 1);
        std::vector<BSONObj> batch1 = {doc};
        responses.emplace_back(kTestNss, CursorId(1), batch1, boost::none, pbrt);
        scheduleNetworkResponses(std::move(responses));

        ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

        ASSERT_TRUE(arm->ready());

        // Still expect the same high water mark as before.
        ASSERT_BSONOBJ_EQ(oldPBRT, arm->getHighWaterMark());

        // Consume next buffered document. This updates the high watermark.
        ASSERT_BSONOBJ_EQ(doc, *unittest::assertGet(arm->nextReady()).getResult());
        ASSERT_BSONOBJ_EQ(pbrt, arm->getHighWaterMark());
        ASSERT_FALSE(arm->ready());

        readyEvent = unittest::assertGet(arm->nextEvent());

        // Deliver empty response with the same PBRT.
        responses.clear();
        std::vector<BSONObj> batch2 = {};
        responses.emplace_back(kTestNss, CursorId(1), batch2, boost::none, pbrt);
        scheduleNetworkResponses(std::move(responses));

        ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

        // No change expected for the high water mark.
        ASSERT_FALSE(arm->ready());
        ASSERT_BSONOBJ_EQ(pbrt, arm->getHighWaterMark());

        readyEvent = unittest::assertGet(arm->nextEvent());

        // Deliver response with an updated PBRT.
        oldPBRT = pbrt;
        responses.clear();
        pbrt = makePostBatchResumeToken(Timestamp(42, 4));
        doc = BSON("_id" << pbrt << "$sortKey" << BSON_ARRAY(pbrt) << "value" << 2);
        std::vector<BSONObj> batch3 = {doc};
        responses.emplace_back(kTestNss, CursorId(1), batch3, boost::none, pbrt);

        scheduleNetworkResponses(std::move(responses));

        ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

        // High water mark should not have been updated by receiving the batch.
        ASSERT_TRUE(arm->ready());
        ASSERT_BSONOBJ_EQ(oldPBRT, arm->getHighWaterMark());

        // Consume next buffered document. This should update the high watermark.
        ASSERT_BSONOBJ_EQ(doc, *unittest::assertGet(arm->nextReady()).getResult());
        ASSERT_BSONOBJ_EQ(pbrt, arm->getHighWaterMark());
        ASSERT_FALSE(arm->ready());

        // Close the cursor. Now the ARM manages no open cursors.
        arm->closeShardCursors({kTestShardIds[0]}, ShardTag::kDefault);
        ASSERT_EQ(0, arm->getNumRemotes());

        // Still expect the same high water mark as before.
        ASSERT_BSONOBJ_EQ(pbrt, arm->getHighWaterMark());
    }

    /**
     * Schedules a "CommandOnShardedViewNotSupportedOnMongod" error response w/ view definition.
     */
    void scheduleNetworkViewResponse(const std::string& ns, const std::string& pipelineJsonArr) {
        BSONObjBuilder viewDefBob;
        viewDefBob.append("ns", ns);
        viewDefBob.append("pipeline", fromjson(pipelineJsonArr));

        BSONObjBuilder bob;
        bob.append("resolvedView", viewDefBob.obj());
        bob.append("ok", 0.0);
        bob.append("errmsg", "Command on view must be executed by mongos");
        bob.append("code", 169);

        std::vector<BSONObj> batch = {bob.obj()};
        scheduleNetworkResponseObjs(batch);
    }

    /**
     * Schedules a list of cursor responses to be returned by the mock network.
     */
    void scheduleNetworkResponses(std::vector<CursorResponse> responses) {
        std::vector<BSONObj> objs;
        objs.reserve(responses.size());
        for (const auto& cursorResponse : responses) {
            // For tests of the AsyncResultsMerger, all CursorResponses scheduled by the tests are
            // subsequent responses, since the AsyncResultsMerger will only ever run getMores.
            objs.push_back(cursorResponse.toBSON(CursorResponse::ResponseType::SubsequentResponse));
        }
        scheduleNetworkResponseObjs(objs);
    }

    /**
     * Schedules a single cursor response to be returned by the mock network.
     */
    void scheduleNetworkResponse(CursorResponse&& response) {
        std::vector<CursorResponse> responses;
        responses.push_back(std::move(response));
        scheduleNetworkResponses(std::move(responses));
    }

    /**
     * Schedules a list of raw BSON command responses to be returned by the mock network.
     */
    void scheduleNetworkResponseObjs(std::vector<BSONObj> objs) {
        executor::NetworkInterfaceMock* net = network();
        net->enterNetwork();
        for (const auto& obj : objs) {
            ASSERT_TRUE(net->hasReadyRequests());
            Milliseconds millis(0);
            executor::RemoteCommandResponse response =
                executor::RemoteCommandResponse::make_forTest(obj, millis);
            executor::TaskExecutor::ResponseStatus responseStatus(response);
            net->scheduleResponse(net->getNextReadyRequest(), net->now(), responseStatus);
        }
        net->runReadyNetworkOperations();
        net->exitNetwork();
    }

    size_t getNumPendingRequests() {
        executor::NetworkInterfaceMock* net = network();
        net->enterNetwork();
        size_t numPending = net->getNumReadyRequests();
        net->exitNetwork();
        return numPending;
    }

    executor::RemoteCommandRequest getNthPendingRequest(size_t n) {
        executor::NetworkInterfaceMock* net = network();
        net->enterNetwork();
        ASSERT_TRUE(net->hasReadyRequests());
        executor::NetworkInterfaceMock::NetworkOperationIterator noi = net->getNthReadyRequest(n);
        // Ensure that we have a valid iterator before dereferencing it.
        ASSERT_FALSE(net->isNetworkOperationIteratorAtEnd(noi));
        executor::RemoteCommandRequest retRequest = noi->getRequest();
        net->exitNetwork();
        return retRequest;
    }

    bool networkHasReadyRequests() {
        executor::NetworkInterfaceMock::InNetworkGuard guard(network());
        return guard->hasReadyRequests();
    }

    void advanceTime(Milliseconds advance) {
        executor::NetworkInterfaceMock::InNetworkGuard guard(network());
        network()->advanceTime(network()->now() + advance);
    }

    void scheduleErrorResponse(executor::TaskExecutor::ResponseStatus rs) {
        invariant(!rs.isOK());
        rs.elapsed = Milliseconds(0);
        executor::NetworkInterfaceMock* net = network();
        net->enterNetwork();
        ASSERT_TRUE(net->hasReadyRequests());
        net->scheduleResponse(net->getNextReadyRequest(), net->now(), rs);
        net->runReadyNetworkOperations();
        net->exitNetwork();
    }

    void runReadyCallbacks() {
        executor::NetworkInterfaceMock* net = network();
        net->enterNetwork();
        net->runReadyNetworkOperations();
        net->exitNetwork();
    }

    // Advance any operations scheduled on 'opCtx's baton, because otherwise they would wait
    // forever. In these fixtures the baton is not driven by a transport layer, so work scheduled on
    // it only progresses when something explicitly calls 'Baton::run'. This schedules a sentinel
    // task and runs the baton until that sentinel completes, which implicitly waits for all
    // previously scheduled work (and fires any timers whose deadline the mock clock has passed) to
    // run first. Pair with 'advanceTime()' / 'getMockClockSource()->advance()' to move the mock
    // clock past a timer deadline before calling this.
    //
    // WARNING: never call this while another thread may be blocked in a wait on the same opCtx's
    // baton (e.g. a BlockingResultsMerger::next() running on a 'launchAsync' thread, which parks
    // in the baton via 'waitForEvent'). DefaultBaton's _sleeping/_notified/notify_one protocol
    // assumes a single runner; a second concurrent runner can consume the one-shot notification
    // or steal queued jobs (including this helper's own sentinel), after which no thread will ever
    // notify the baton again and both threads deadlock.
    void runScheduledTasks(OperationContext* opCtx) {
        Atomic<bool> didRun{false};
        auto baton = opCtx->getBaton();
        auto clockSource = opCtx->getServiceContext()->getPreciseClockSource();

        // Schedule a sentinel that runs only after all previously scheduled tasks have run. Waiting
        // for the sentinel to complete thus waits for all earlier baton work, too.
        baton->schedule([&](Status status) { didRun.store(true); });
        while (!didRun.load()) {
            baton->run(clockSource);
        }
    }

    /**
     * Sleep-poll until 'pred' holds (max ~10s), emitting a progress log line every 100 polls so a
     * masked hang fails this test loudly instead of consuming the suite's timeout. On exhausting
     * the budget, run 'unwind' to release whatever thread the wait depends on, then FAIL. Callers
     * should interrupt an opCtx if a worker may be parked in next(), or pump callbacks if a kill
     * thread is in flight; never call kill() from unwind.
     *
     * 'onEachStep' runs between polls - in case the caller needs to do something like invoke
     * 'runReadyCallbacks()' when the condition depends on an executor task.
     */
    template <std::predicate Pred, std::invocable EachStep, std::invocable Unwind>
    void waitForCondition(Pred pred, EachStep onEachStep, std::string what, Unwind unwind) {
        static const auto timeBudget = Seconds{10};
        const auto deadline = Date_t::now() + timeBudget;
        size_t iterations = 0;
        while (!pred() && Date_t::now() < deadline) {
            if (++iterations % 100 == 0) {
                LOGV2(13556400,
                      "waitForCondition: {what} (iterations={iterations})",
                      "what"_attr = what,
                      "iterations"_attr = iterations);
            }
            sleepmillis(1);
            onEachStep();
        }
        if (!pred()) {
            unwind();
            FAIL(str::stream() << "Timed out after " << timeBudget.toString() << " and "
                               << iterations << " polls: " << what);
        }
    }

    /**
     * Waits for an ARM kill future while pumping the executor, so cancelled callbacks drain without
     * relying on executor shutdown to flush them.
     */
    template <class FutureType>
    void waitForKillFuture(FutureType& killFuture) {
        waitForCondition([&] { return killFuture.isReady(); },
                         [this] { runReadyCallbacks(); },
                         "Waiting for ARM kill future",
                         [] {});
        killFuture.wait();
    }

    /**
     * Waits until the ARM has scheduled the killCursors command for an open cursor (proving it
     * has progressed past its cancel step). If the wait's budget is exhausted, a kill thread is
     * already in flight, so 'kill()' cannot be re-entered; instead flush ready callbacks so
     * that thread's future gets signaled and it can unwind before the wait FAILs (see
     * 'waitForCondition').
     */
    void waitForKillCursorsIssued() {
        waitForCondition(
            [this] {
                return networkHasReadyRequests() && getNthPendingRequest(0u).cmdObj["killCursors"];
            },
            [] {},
            "Waiting for killCursors command to be scheduled",
            [this] { runReadyCallbacks(); });
    }

    /**
     * Asserts that the remote at 'remoteIdx' is in the 'StateT' alternative of the ARM's private
     * per-remote 'RemoteState'. 'ResultsMergerTestFixture' is a friend of 'AsyncResultsMerger';
     * derived TEST_F classes are not, so tests route state probes through here.
     */
    template <class StateT>
    void assertRemoteState(const AsyncResultsMerger& arm, std::size_t remoteIdx) const {
        std::lock_guard lk(arm._mutex);
        invariant(remoteIdx < arm._remotes.size());
        const auto& state = arm._remotes[remoteIdx]->state;
        ASSERT_TRUE(std::holds_alternative<StateT>(state))
            << "unexpected state: " << AsyncResultsMerger::stateName(state);
    }

    void blackHoleNextRequest() {
        executor::NetworkInterfaceMock* net = network();
        net->enterNetwork();
        ASSERT_TRUE(net->hasReadyRequests());
        net->blackHole(net->getNextReadyRequest());
        net->exitNetwork();
    }

    void assertKillCursorsCmdHasCursorId(const BSONObj& killCmd, CursorId cursorId) {
        ASSERT_TRUE(killCmd.hasElement("killCursors"));
        ASSERT_EQ(killCmd["cursors"].type(), BSONType::array);

        size_t numCursors = 0;
        for (auto&& cursor : killCmd["cursors"].Obj()) {
            ASSERT_EQ(cursor.type(), BSONType::numberLong);
            ASSERT_EQ(cursor.numberLong(), cursorId);
            ++numCursors;
        }
        ASSERT_EQ(numCursors, 1u);
    }

    void assertKillCursorsCmdTargetsNamespace(const executor::RemoteCommandRequest& request,
                                              const NamespaceString& nss) {
        ASSERT_EQ(request.cmdObj["killCursors"].valueStringData(), nss.coll());
        ASSERT_EQ(request.dbname, nss.dbName());
    }

    RemoteCursor makeRemoteCursor(ShardId shardId, HostAndPort host, CursorResponse response) {
        RemoteCursor remoteCursor;
        remoteCursor.setShardId(std::move(shardId));
        remoteCursor.setHostAndPort(std::move(host));
        remoteCursor.setCursorResponse(std::move(response));
        return remoteCursor;
    }

    ClockSourceMock* getMockClockSource() {
        ClockSourceMock* mockClock = dynamic_cast<ClockSourceMock*>(
            operationContext()->getServiceContext()->getPreciseClockSource());
        invariant(mockClock);
        return mockClock;
    }
};

}  // namespace mongo

#undef MONGO_LOGV2_DEFAULT_COMPONENT
