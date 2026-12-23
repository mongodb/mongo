// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/client.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/exec/sbe/expressions/expression.h"
#include "mongo/db/exec/sbe/expressions/sbe_fn_names.h"
#include "mongo/db/exec/sbe/sbe_plan_stage_test.h"
#include "mongo/db/exec/sbe/sbe_unittest_assert.h"
#include "mongo/db/exec/sbe/stages/exchange_gather.h"
#include "mongo/db/exec/sbe/stages/filter.h"
#include "mongo/db/exec/sbe/stages/scan.h"
#include "mongo/db/exec/sbe/stages/stages.h"
#include "mongo/db/exec/sbe/stages/virtual_scan.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/memory_tracking/shared_memory_budget.h"
#include "mongo/db/query/compiler/physical_model/query_solution/stage_types.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/plan_executor_sbe.h"
#include "mongo/db/query/plan_yield_policy.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/db/query/stage_builder/sbe/gen_helpers.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/locker.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/stdx/thread.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/concurrency/notification.h"
#include "mongo/util/concurrency/thread_name.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

namespace mongo::sbe {
/**
 * This file contains tests for sbe::ExchangeGather.
 */
namespace {

/**
 * Passes its child's rows through. The original runs normally, but the last of its parallel clones
 * throws from prepare() or open(), as chosen by 'failIn', so that one of ExchangeGather's producers
 * fails to prepare or to open its plan. 'failures' counts the clones that threw.
 */
class FailProducerStage final : public PlanStage {
public:
    enum class FailIn { kPrepare, kOpen };

    FailProducerStage(std::unique_ptr<PlanStage> child,
                      std::shared_ptr<std::atomic<int>> failures,
                      FailIn failIn = FailIn::kPrepare,
                      bool fail = false)
        : PlanStage("fail_producer", nullptr, kEmptyPlanNodeId, false),
          _failures(std::move(failures)),
          _failIn(failIn),
          _fail(fail) {
        _children.emplace_back(std::move(child));
    }

    std::unique_ptr<PlanStage> clone() const final {
        return std::make_unique<FailProducerStage>(
            _children[0]->clone(), _failures, _failIn, _fail);
    }

    std::vector<std::unique_ptr<PlanStage>> cloneForParallelExecution(CompileCtx& ctx,
                                                                      size_t dop) const final {
        auto clones = _children[0]->cloneForParallelExecution(ctx, dop);
        for (size_t i = 0; i < clones.size(); ++i) {
            clones[i] = std::make_unique<FailProducerStage>(
                std::move(clones[i]), _failures, _failIn, /*fail=*/i + 1 == clones.size());
        }
        return clones;
    }

    void prepare(CompileCtx& ctx) final {
        if (_fail && _failIn == FailIn::kPrepare) {
            _failures->fetch_add(1);
            uasserted(ErrorCodes::InternalError, "producer failed to prepare");
        }
        _children[0]->prepare(ctx);
    }

    value::SlotAccessor* getAccessor(CompileCtx& ctx, value::SlotId slot) final {
        return _children[0]->getAccessor(ctx, slot);
    }

    void open(bool reOpen) final {
        _commonStats.opens++;
        if (_fail && _failIn == FailIn::kOpen) {
            _failures->fetch_add(1);
            uasserted(ErrorCodes::InternalError, "producer failed to open");
        }
        _children[0]->open(reOpen);
    }

    PlanState getNext() final {
        return trackPlanState(_children[0]->getNext());
    }

    void close() final {
        trackClose();
        _children[0]->close();
    }

    std::unique_ptr<PlanStageStats> getStats(bool includeDebugInfo) const final {
        auto stats = std::make_unique<PlanStageStats>(_commonStats);
        stats->children.emplace_back(_children[0]->getStats(includeDebugInfo));
        return stats;
    }

    const SpecificStats* getSpecificStats() const final {
        return nullptr;
    }

    void doDebugPrint(std::vector<DebugPrinter::Block>&, DebugPrintInfo&) const final {}

    size_t estimateCompileTimeSize() const final {
        return sizeof(*this) + _children[0]->estimateCompileTimeSize();
    }

private:
    const std::shared_ptr<std::atomic<int>> _failures;
    const FailIn _failIn;
    const bool _fail;
};

/**
 * Passes its child's rows through, and calls 'onDestroy' when destroyed, before its child is.
 */
class OnDestroyStage final : public PlanStage {
public:
    OnDestroyStage(std::unique_ptr<PlanStage> child, std::function<void()> onDestroy)
        : PlanStage("on_destroy", nullptr, kEmptyPlanNodeId, false),
          _onDestroy(std::move(onDestroy)) {
        _children.emplace_back(std::move(child));
    }

    ~OnDestroyStage() override {
        if (_onDestroy) {
            _onDestroy();
        }
    }

    std::unique_ptr<PlanStage> clone() const final {
        return std::make_unique<OnDestroyStage>(_children[0]->clone(), nullptr);
    }

    void prepare(CompileCtx& ctx) final {
        _children[0]->prepare(ctx);
    }

    value::SlotAccessor* getAccessor(CompileCtx& ctx, value::SlotId slot) final {
        return _children[0]->getAccessor(ctx, slot);
    }

    void open(bool reOpen) final {
        _commonStats.opens++;
        _children[0]->open(reOpen);
    }

    PlanState getNext() final {
        return trackPlanState(_children[0]->getNext());
    }

    void close() final {
        trackClose();
        _children[0]->close();
    }

    std::unique_ptr<PlanStageStats> getStats(bool includeDebugInfo) const final {
        auto stats = std::make_unique<PlanStageStats>(_commonStats);
        stats->children.emplace_back(_children[0]->getStats(includeDebugInfo));
        return stats;
    }

    const SpecificStats* getSpecificStats() const final {
        return nullptr;
    }

    void doDebugPrint(std::vector<DebugPrinter::Block>&, DebugPrintInfo&) const final {}

    size_t estimateCompileTimeSize() const final {
        return sizeof(*this) + _children[0]->estimateCompileTimeSize();
    }

private:
    std::function<void()> _onDestroy;
};

}  // namespace

class ExchangeGatherTest : public PlanStageTestFixture {
public:
    void tearDown() override {
        // Every plan of the test is gone by now, and so are the locks of its producers.
        assertProducersHoldNoLocks();
        PlanStageTestFixture::tearDown();
    }

    // Returns a description of every lock held by the operations of the producers leased by the
    // current thread, i.e. by the worker Clients named after it (see
    // ExchangeWorkerPool::acquire()). Only meant to be called while the producers are idle, e.g.
    // right after close(): a producer must never keep a lock outside of its jobs, even once the
    // plan is closed, since a closed plan can stay around (e.g. until its cursor is destroyed)
    // while the consumer has yielded its own.
    std::vector<std::string> locksHeldByProducers() {
        const auto workerPrefix = std::string{getThreadName()} + "-";
        std::vector<std::string> held;
        ServiceContext::LockedClientsCursor cursor(getServiceContext());
        while (auto* client = cursor.next()) {
            if (client == Client::getCurrent() || !client->desc().starts_with(workerPrefix)) {
                continue;
            }
            ClientLock lk(client);
            auto* opCtx = client->getOperationContext();
            if (!opCtx) {
                // The worker has been given back to the pool.
                continue;
            }
            auto lockerInfo = shard_role_details::getLocker(opCtx)->getLockerInfo(boost::none);
            for (const auto& lock : lockerInfo.locks) {
                held.push_back(str::stream()
                               << client->desc() << " holds " << toStringForLogging(lock.resourceId)
                               << " in mode " << modeName(lock.mode));
            }
        }
        return held;
    }

    // Waits until none of the producers leased by the current thread holds the global lock, and
    // returns false if they still do after 'timeout'. Unlike locksHeldByProducers(), it can be
    // called while the producers are running, as it only reads their lockers' atomic client state.
    bool waitForProducersToReleaseTheGlobalLock(Milliseconds timeout) {
        const auto workerPrefix = std::string{getThreadName()} + "-";
        Timer timer;
        while (true) {
            bool anyHolding = false;
            ServiceContext::LockedClientsCursor cursor(getServiceContext());
            while (auto* client = cursor.next()) {
                if (client == Client::getCurrent() || !client->desc().starts_with(workerPrefix)) {
                    continue;
                }
                ClientLock lk(client);
                if (auto* opCtx = client->getOperationContext(); opCtx &&
                    shard_role_details::getLocker(opCtx)->getClientState() !=
                        Locker::ClientState::kInactive) {
                    anyHolding = true;
                }
            }
            if (!anyHolding) {
                return true;
            }
            if (timer.elapsed() >= timeout) {
                return false;
            }
            sleepmillis(1);
        }
    }

    void assertProducersHoldNoLocks() {
        auto held = locksHeldByProducers();
        std::string joined;
        str::joinStringDelim(held, &joined, ';');
        ASSERT_TRUE(held.empty()) << "producers still hold locks: " << joined;
    }

    std::unique_ptr<PlanStage> makeExchangeGather(std::unique_ptr<PlanStage> input,
                                                  value::SlotVector inputVals,
                                                  size_t dop) {
        return std::make_unique<ExchangeGather>(
            std::move(input), std::move(inputVals), dop, getYieldPolicy(), kEmptyPlanNodeId);
    }

    void setupAndCancelInfiniteQuery(const BSONArray& inputData) {
        auto [scanSlot, scanStage] = generateVirtualScan(inputData);
        auto stage = std::make_unique<ExchangeGather>(std::move(scanStage),
                                                      value::SlotVector{scanSlot},
                                                      4 /* dop */,
                                                      getYieldPolicy(),
                                                      kEmptyPlanNodeId);
        // Make every virtual scan block until its operation is interrupted.
        FailPointEnableBlock hangVirtualScan("hangVirtualScan");

        auto* serviceContext = getServiceContext();
        // The query thread owns the OperationContext and resets its holder when done; the main
        // thread only uses this raw pointer, which is published before 'started' is set and stays
        // valid until the operation is killed.
        OperationContext* queryOpCtxPtr = nullptr;
        Status queryStatus = Status::OK();
        std::vector<std::string> producerLocks;
        Notification<void> started;

        stdx::thread queryThread([&] {
            Client::initThread("ExchangeGatherQuery", serviceContext->getService());
            auto queryOpCtx = cc().makeOperationContext();
            queryOpCtxPtr = queryOpCtx.get();
            auto ctx = makeCompileCtx();
            stage->attachToOperationContext(queryOpCtx.get());
            try {
                stage->prepare(*ctx);
                stage->open(false);
                started.set();
                stage->getNext();
            } catch (const DBException& ex) {
                queryStatus = ex.toStatus();
            }
            stage->close();
            producerLocks = locksHeldByProducers();
            stage->detachFromOperationContext();
            stage.reset();
        });

        started.get(operationContext());
        sleepsecs(1);
        {
            auto* client = queryOpCtxPtr->getClient();
            ClientLock lk(client);
            serviceContext->killOperation(lk, queryOpCtxPtr, ErrorCodes::Interrupted);
        }

        // The query must notice the interrupt within a reasonable time.
        Timer timer;
        queryThread.join();
        ASSERT_LT(timer.elapsed(), Seconds(10));
        ASSERT_EQ(queryStatus, ErrorCodes::Interrupted);
        ASSERT_TRUE(producerLocks.empty()) << "producers still hold locks after close()";
    }

    // Runs a parallel query whose originating operation holds the global lock in 'queryMode', while
    // another operation queues a global lock request in 'conflictingMode'. Verifies that the
    // conflicting request can be granted, i.e. that the query doesn't deadlock against it.
    // 'phase' is the point of the query execution at which the conflicting request gets queued.
    enum class QueryPhase { kOpen, kGetNext, kClose, kIdleQuery };
    void runConflictingLockTest(LockMode queryMode, LockMode conflictingMode, QueryPhase phase);

    void setupAndTimeoutInfiniteQuery(const BSONArray& inputData) {
        auto [scanSlot, scanStage] = generateVirtualScan(inputData);
        auto stage = std::make_unique<ExchangeGather>(std::move(scanStage),
                                                      value::SlotVector{scanSlot},
                                                      4 /* dop */,
                                                      getYieldPolicy(),
                                                      kEmptyPlanNodeId);
        // Make every virtual scan block until its operation is interrupted.
        FailPointEnableBlock hangVirtualScan("hangVirtualScan");

        auto* serviceContext = getServiceContext();
        Status queryStatus = Status::OK();
        std::vector<std::string> producerLocks;
        Notification<void> started;

        stdx::thread queryThread([&] {
            Client::initThread("ExchangeGatherQuery", serviceContext->getService());
            ServiceContext::UniqueOperationContext queryOpCtx = cc().makeOperationContext();
            queryOpCtx->setDeadlineAfterNowBy(Seconds{1}, ErrorCodes::ExceededTimeLimit);
            auto ctx = makeCompileCtx();
            stage->attachToOperationContext(queryOpCtx.get());
            try {
                stage->prepare(*ctx);
                stage->open(false);
                started.set();
                stage->getNext();
            } catch (const DBException& ex) {
                queryStatus = ex.toStatus();
            }
            stage->close();
            producerLocks = locksHeldByProducers();
            stage->detachFromOperationContext();
            stage.reset();
        });

        started.get(operationContext());

        // The query must notice the interrupt within a reasonable time.
        Timer timer;
        queryThread.join();
        ASSERT_LT(timer.elapsed(), Seconds(5));
        ASSERT_EQ(queryStatus, ErrorCodes::ExceededTimeLimit);
        ASSERT_TRUE(producerLocks.empty()) << "producers still hold locks after close()";
    }

    // Creates 'nss' with 'docs' in it.
    void createCollection(const NamespaceString& nss, const std::vector<BSONObj>& docs) {
        ASSERT_OK(
            storageInterface()->createCollection(operationContext(), nss, CollectionOptions()));
        AutoGetCollection agc(operationContext(), nss, LockMode::MODE_IX);
        WriteUnitOfWork wuow{operationContext()};
        ASSERT_OK(Helpers::insert(operationContext(), *agc, docs));
        wuow.commit();
    }

    // Returns 'kNumDocs' documents {_id: i, a: i, c: tag}.
    static std::vector<BSONObj> makeDocs(int tag = 0) {
        std::vector<BSONObj> docs;
        for (int i = 0; i < kNumDocs; ++i) {
            docs.push_back(BSON("_id" << i << "a" << i << "c" << tag));
        }
        return docs;
    }

    // Builds ExchangeGather(dop=4) -> Scan over the collection 'uuid', exposing 'fieldNames' in
    // 'fieldSlots'.
    static std::unique_ptr<PlanStage> makeParallelScan(const UUID& uuid,
                                                       const DatabaseName& dbName,
                                                       std::vector<std::string> fieldNames,
                                                       value::SlotVector fieldSlots,
                                                       PlanYieldPolicySBE* yieldPolicy) {
        auto scan = makeS<ScanStage>(uuid,
                                     dbName,
                                     /*recordSlot=*/boost::none,
                                     /*recordIdSlot=*/boost::none,
                                     /*snapshotIdSlot=*/boost::none,
                                     /*indexIdentSlot=*/boost::none,
                                     /*indexKeySlot=*/boost::none,
                                     /*indexKeyPatternSlot=*/boost::none,
                                     std::move(fieldNames),
                                     fieldSlots,
                                     /*minRecordIdSlot=*/boost::none,
                                     /*maxRecordIdSlot=*/boost::none,
                                     /*forward=*/true,
                                     /*yieldPolicy=*/nullptr,
                                     kEmptyPlanNodeId,
                                     /*scanOpenCallback=*/nullptr,
                                     /*participateInTrialRunTracking=*/false);
        return makeS<ExchangeGather>(std::move(scan),
                                     std::move(fieldSlots),
                                     /*dop=*/4,
                                     yieldPolicy,
                                     kEmptyPlanNodeId,
                                     /*participateInTrialRunTracking=*/false);
    }

    static long long actualDop(const PlanStage& gather) {
        return gather.getStats(/*includeDebugInfo=*/true)->debugInfo["actualDop"].numberLong();
    }

    void runParallelScanWithSecondaries(bool scanSecondary);

    static constexpr int kNumDocs = 500;
    const NamespaceString _nss =
        NamespaceString::createNamespaceString_forTest("testdb.exchange_gather");
};

TEST_F(ExchangeGatherTest, DuplicateInputSlotsAreRejected) {
    auto [scanSlot, scanStage] = generateVirtualScan(BSON_ARRAY(1 << 2 << 3));

    ASSERT_THROWS_CODE(
        makeExchangeGather(std::move(scanStage), value::SlotVector{scanSlot, scanSlot}, 2),
        DBException,
        13436501);
}

TEST_F(ExchangeGatherTest, DegreeOfParallelismBelowTwoIsRejected) {
    auto [scanSlot, scanStage] = generateVirtualScan(BSON_ARRAY(1 << 2 << 3));

    ASSERT_THROWS_CODE(makeExchangeGather(std::move(scanStage), value::SlotVector{scanSlot}, 1),
                       DBException,
                       13436500);
}

TEST_F(ExchangeGatherTest, EmptyInputProducesNoResults) {
    auto makeStageFn = [this](value::SlotId scanSlot, std::unique_ptr<PlanStage> scanStage) {
        auto stage = makeExchangeGather(std::move(scanStage), value::SlotVector{scanSlot}, 2);
        return std::make_pair(scanSlot, std::move(stage));
    };

    auto [inputTag, inputVal] = stage_builder::makeValue(BSONArray{});
    auto [expectedTag, expectedVal] = stage_builder::makeValue(BSONArray{});
    runTest(inputTag, inputVal, expectedTag, expectedVal, makeStageFn);
}

TEST_F(ExchangeGatherTest, CloneProducesAnIndependentlyUsableCopy) {
    auto [scanSlot, scanStage] = generateVirtualScan(BSON_ARRAY(1 << 2 << 3));
    // dop (4) exceeds the number of input elements (3), so this stays on the single-threaded
    // fallback path.
    auto original = makeExchangeGather(std::move(scanStage), value::SlotVector{scanSlot}, 4);

    auto clone = original->clone();

    auto ctx = makeCompileCtx();
    auto* accessor = prepareTree(ctx.get(), clone.get(), scanSlot);
    value::TagValueOwned results =
        value::TagValueOwned::fromRaw(getAllResults(clone.get(), accessor));

    value::TagValueOwned expected =
        value::TagValueOwned::fromRaw(stage_builder::makeValue(BSON_ARRAY(1 << 2 << 3)));

    ASSERT_SBE_VALUE_EQ(results.tag(), results.value(), expected.tag(), expected.value());

    clone->close();
    assertProducersHoldNoLocks();
}

TEST_F(ExchangeGatherTest, ParallelVirtualScanClonesInheritYieldPolicy) {
    // The original scan carries a yield policy; clones must inherit it, so that
    // ExchangeGather::prepare() can replace it with a fresh per-producer policy.
    auto [arrTag, arrVal] = stage_builder::makeValue(BSON_ARRAY(1 << 2 << 3 << 4));
    VirtualScanStage scanStage(kEmptyPlanNodeId,
                               generateSlotId(),
                               value::TagValueMaybeOwned::fromRaw(true, arrTag, arrVal),
                               getYieldPolicy());

    auto ctx = makeCompileCtx();
    // dop (2) is lower than the number of input elements (4), so the scan splits in two.
    auto clones = scanStage.cloneForParallelExecution(*ctx, 2);
    ASSERT_EQ(clones.size(), 2);
    for (auto& clone : clones) {
        ASSERT_TRUE(clone->hasYieldPolicy());
    }
}

TEST_F(ExchangeGatherTest, StatsReportRequestedAndActualDop) {
    auto [scanSlot, scanStage] = generateVirtualScan(BSON_ARRAY(1 << 2 << 3));
    // dop (4) exceeds the number of input elements (3), so this stays on the single-threaded
    // fallback path.
    auto stage = makeExchangeGather(std::move(scanStage), value::SlotVector{scanSlot}, 4);

    auto ctx = makeCompileCtx();
    auto accessor = prepareTree(ctx.get(), stage.get(), scanSlot);
    exhaustStage(stage.get(), accessor);

    auto stats = stage->getStats(true /* includeDebugInfo */);
    ASSERT_EQ(stats->debugInfo["dop"].numberLong(), 4);
    // The input is too small to split at the requested dop, so ExchangeGather must fall back to
    // a single producer.
    ASSERT_EQ(stats->debugInfo["actualDop"].numberLong(), 1);

    stage->close();
    assertProducersHoldNoLocks();
}

TEST_F(ExchangeGatherTest, GathersAllValuesSingleThreadedFallback) {
    auto makeStageFn = [this](value::SlotId scanSlot, std::unique_ptr<PlanStage> scanStage) {
        // dop (6) exceeds the number of input elements (5), so this stays on the single-threaded
        // fallback path.
        auto stage = makeExchangeGather(std::move(scanStage), value::SlotVector{scanSlot}, 6);
        return std::make_pair(scanSlot, std::move(stage));
    };

    auto [inputTag, inputVal] = stage_builder::makeValue(BSON_ARRAY(1 << 2 << 3 << 4 << 5));
    auto [expectedTag, expectedVal] = stage_builder::makeValue(BSON_ARRAY(1 << 2 << 3 << 4 << 5));
    runTest(inputTag, inputVal, expectedTag, expectedVal, makeStageFn);
}

TEST_F(ExchangeGatherTest, GathersAllValuesSingleThreadedFallbackNoThreadsAvailable) {
    unittest::ServerParameterGuard maxWorkersZero("internalQuerySBEExchangeMaxWorkers", 0);

    auto makeStageFn = [this](value::SlotId scanSlot, std::unique_ptr<PlanStage> scanStage) {
        // dop (3) is lower than the number of input elements (5), but parallel execution is
        // disabled by setting the thread pool to 0 capacity.
        auto stage = makeExchangeGather(std::move(scanStage), value::SlotVector{scanSlot}, 3);
        return std::make_pair(scanSlot, std::move(stage));
    };

    auto [inputTag, inputVal] = stage_builder::makeValue(BSON_ARRAY(1 << 2 << 3 << 4 << 5));
    auto [expectedTag, expectedVal] = stage_builder::makeValue(BSON_ARRAY(1 << 2 << 3 << 4 << 5));
    runTest(inputTag, inputVal, expectedTag, expectedVal, makeStageFn);
}

TEST_F(ExchangeGatherTest, GathersMultipleSlotsTogetherSingleThreadedFallback) {
    auto makeStageFn = [this](value::SlotVector scanSlots, std::unique_ptr<PlanStage> scanStage) {
        // dop (4) exceeds the number of input rows (3), so this stays on the single-threaded
        // fallback path.
        auto stage = makeExchangeGather(std::move(scanStage), scanSlots, 4);
        return std::make_pair(scanSlots, std::move(stage));
    };

    auto rows = BSON_ARRAY(BSON_ARRAY(1 << 10) << BSON_ARRAY(2 << 20) << BSON_ARRAY(3 << 30));
    auto [inputTag, inputVal] = stage_builder::makeValue(rows);
    auto [expectedTag, expectedVal] = stage_builder::makeValue(rows);

    // Each subarray must stay grouped together in the output: ExchangeGather must route every
    // exposed slot through the same producer index on every call to getNext().
    runTestMulti(2 /* numInputSlots */, inputTag, inputVal, expectedTag, expectedVal, makeStageFn);
}

TEST_F(ExchangeGatherTest, GathersAllValues) {
    auto makeStageFn = [this](value::SlotId scanSlot, std::unique_ptr<PlanStage> scanStage) {
        // dop (3) is lower than the number of input elements (5), so VirtualScanStage will split
        // the source data into a (2) + (2) + (1) parallel sources.
        auto stage = makeExchangeGather(std::move(scanStage), value::SlotVector{scanSlot}, 3);
        return std::make_pair(scanSlot, std::move(stage));
    };

    auto [inputTag, inputVal] = stage_builder::makeValue(BSON_ARRAY(1 << 2 << 3 << 4 << 5));

    auto ctx = makeCompileCtx();
    value::TagValueOwned resultsOwned =
        value::TagValueOwned::fromRaw(runTest(ctx.get(), inputTag, inputVal, makeStageFn));

    // Order of values is non-deterministic, convert Array values into Set values.
    value::TagValueOwned resultsSetOwned = value::TagValueOwned::fromRaw(
        value::makeNewInternalHashSet(resultsOwned.tag(), resultsOwned.value()));
    value::TagValueOwned expectedOwned =
        value::TagValueOwned::fromRaw(stage_builder::makeValue(BSON_ARRAY(1 << 2 << 3 << 4 << 5)));
    value::TagValueOwned expectedSetOwned = value::TagValueOwned::fromRaw(
        value::makeNewInternalHashSet(expectedOwned.tag(), expectedOwned.value()));
    ASSERT_SBE_VALUE_EQ(resultsSetOwned.tag(),
                        resultsSetOwned.value(),
                        expectedSetOwned.tag(),
                        expectedSetOwned.value());
}

// Producers need the consumer's main collection: if it doesn't exist, run single-threaded.
TEST_F(ExchangeGatherTest, NonExistentMainCollectionRunsSingleThreaded) {
    const auto input = BSON_ARRAY(1 << 2 << 3 << 4 << 5 << 6 << 7 << 8);
    auto runAndGetActualDop = [&] {
        auto [scanSlot, scanStage] = generateVirtualScan(input);
        auto stage = makeExchangeGather(std::move(scanStage), value::SlotVector{scanSlot}, 4);
        auto ctx = makeCompileCtx();
        auto accessor = prepareTree(ctx.get(), stage.get(), scanSlot);
        ASSERT_EQ(exhaustStage(stage.get(), accessor), static_cast<size_t>(input.nFields()));
        const auto actualDop =
            stage->getStats(/*includeDebugInfo=*/true)->debugInfo["actualDop"].numberLong();
        stage->close();
        assertProducersHoldNoLocks();
        return actualDop;
    };

    // Without a MultipleCollectionAccessor, the same plan runs in parallel.
    ASSERT_GTE(runAndGetActualDop(), 2);

    const auto nss =
        NamespaceString::createNamespaceString_forTest("testdb.exchange_gather_missing");
    auto acquisition =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), nss, AcquisitionPrerequisites::kRead),
                          MODE_IS);
    ASSERT_FALSE(acquisition.exists());
    MultipleCollectionAccessor mca(acquisition);
    attachCollectionAcquisition(mca);

    ASSERT_EQ(runAndGetActualDop(), 1);
}

// The producers must read through acquisitions made on their own OperationContexts: the consumer's
// acquisitions are thread-unsafe, and are released or invalidated whenever the consumer yields.
// Preparing a parallel plan must therefore take no references on the consumer's acquisitions.
TEST_F(ExchangeGatherTest, ProducersUseTheirOwnAcquisitions) {
    createCollection(_nss, makeDocs());
    MultipleCollectionAccessor mca(
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), _nss, AcquisitionPrerequisites::kRead),
                          MODE_IS));
    attachCollectionAcquisition(mca);
    const auto uuid = mca.getMainCollection()->uuid();

    const auto& consumerResources =
        shard_role_details::TransactionResources::get(operationContext());

    // Returns the number of references the prepared plan holds on the consumer's acquisitions, and
    // the number of producers it runs with.
    auto prepareAndCountReferences = [&]() -> std::pair<int64_t, long long> {
        auto aSlot = generateSlotId();
        resetYieldPolicy();
        auto root = makeParallelScan(uuid, _nss.dbName(), {"a"}, {aSlot}, getYieldPolicy());
        const auto referencesBefore = consumerResources.collectionAcquisitionReferences;
        auto ctx = makeCompileCtx();
        prepareTree(ctx.get(), root.get(), aSlot);
        const auto references =
            consumerResources.collectionAcquisitionReferences - referencesBefore;
        const auto dop = actualDop(*root);
        root->close();
        assertProducersHoldNoLocks();
        return {references, dop};
    };

    const auto [parallelReferences, parallelDop] = prepareAndCountReferences();
    ASSERT_GTE(parallelDop, 2) << "the producers could not acquire the collection";

    int64_t serialReferences = 0;
    {
        unittest::ServerParameterGuard noWorkers("internalQuerySBEExchangeMaxWorkers", 0);
        const auto [references, dop] = prepareAndCountReferences();
        ASSERT_EQ(dop, 1);
        serialReferences = references;
    }

    ASSERT_EQ(parallelReferences, serialReferences);
}

// Returning a worker to the pool destroys its OperationContext, whose TransactionResources assert
// that no acquisition is left. Destroying a running parallel plan without close() must therefore
// release every acquisition its producers hold before giving their workers back.
TEST_F(ExchangeGatherTest, DestroyWithoutCloseReleasesProducerAcquisitions) {
    createCollection(_nss, makeDocs());
    MultipleCollectionAccessor mca(
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), _nss, AcquisitionPrerequisites::kRead),
                          MODE_IS));
    attachCollectionAcquisition(mca);
    const auto uuid = mca.getMainCollection()->uuid();

    auto& pool = ExchangeWorkerPool::get(getServiceContext());
    long long dop = 0;
    {
        auto aSlot = generateSlotId();
        resetYieldPolicy();
        auto root = makeParallelScan(uuid, _nss.dbName(), {"a"}, {aSlot}, getYieldPolicy());
        auto ctx = makeCompileCtx();
        prepareTree(ctx.get(), root.get(), aSlot);
        dop = actualDop(*root);
        ASSERT_GTE(dop, 2) << "the producers could not acquire the collection";
        // Leave the producers with an open cursor on the collection.
        ASSERT_EQ(root->getNext(), PlanState::ADVANCED);
    }

    ASSERT_GTE(pool.idleCount(), static_cast<size_t>(dop));
}

// A consumer whose policy cannot release locks (e.g. INTERRUPT_ONLY in a multi-document
// transaction) has no deadlock-avoidance protocol while waiting for producers, so the exchange
// must fall back to single-threaded execution.
TEST_F(ExchangeGatherTest, NonYieldingConsumerPolicyFallsBackToSingleThreaded) {
    createCollection(_nss, makeDocs());
    MultipleCollectionAccessor mca(
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), _nss, AcquisitionPrerequisites::kRead),
                          MODE_IS));
    attachCollectionAcquisition(mca);
    const auto uuid = mca.getMainCollection()->uuid();

    auto interruptOnly = PlanYieldPolicySBE::make(operationContext(),
                                                  PlanYieldPolicy::YieldPolicy::INTERRUPT_ONLY,
                                                  &operationContext()->fastClockSource(),
                                                  0,
                                                  Milliseconds::zero());
    auto aSlot = generateSlotId();
    auto root = makeParallelScan(uuid, _nss.dbName(), {"a"}, {aSlot}, interruptOnly.get());
    auto ctx = makeCompileCtx();
    auto* accessor = prepareTree(ctx.get(), root.get(), aSlot);
    ASSERT_EQ(exhaustStage(root.get(), accessor), static_cast<size_t>(kNumDocs));
    ASSERT_EQ(actualDop(*root), 1);
    root->close();
    assertProducersHoldNoLocks();
}

// With a YIELD_AUTO consumer and the yield knobs set to fire on every getNext(), the producers
// yield mid-batch through their own per-producer policies and still return every document.
TEST_F(ExchangeGatherTest, ParallelScanWithYieldingProducers) {
    createCollection(_nss, makeDocs());
    MultipleCollectionAccessor mca(
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), _nss, AcquisitionPrerequisites::kRead),
                          MODE_IS));
    attachCollectionAcquisition(mca);
    const auto uuid = mca.getMainCollection()->uuid();

    // Force every getNext() to pass the yield check.
    unittest::ServerParameterGuard yieldIterations("internalQueryExecYieldIterations", 1);

    // The policy must be created after acquiring, or the construction-time override downgrades
    // it to INTERRUPT_ONLY.
    resetYieldPolicy();
    auto aSlot = generateSlotId();
    auto scan = makeS<ScanStage>(uuid,
                                 _nss.dbName(),
                                 /*recordSlot=*/boost::none,
                                 /*recordIdSlot=*/boost::none,
                                 /*snapshotIdSlot=*/boost::none,
                                 /*indexIdentSlot=*/boost::none,
                                 /*indexKeySlot=*/boost::none,
                                 /*indexKeyPatternSlot=*/boost::none,
                                 std::vector<std::string>{"a"},
                                 value::SlotVector{aSlot},
                                 /*minRecordIdSlot=*/boost::none,
                                 /*maxRecordIdSlot=*/boost::none,
                                 /*forward=*/true,
                                 getYieldPolicy(),
                                 kEmptyPlanNodeId,
                                 /*scanOpenCallback=*/nullptr,
                                 /*participateInTrialRunTracking=*/false);
    auto root = makeS<ExchangeGather>(std::move(scan),
                                      value::SlotVector{aSlot},
                                      /*dop=*/4,
                                      getYieldPolicy(),
                                      kEmptyPlanNodeId,
                                      /*participateInTrialRunTracking=*/false);

    auto ctx = makeCompileCtx();
    auto* accessor = prepareTree(ctx.get(), root.get(), aSlot);

    std::vector<int> results;
    while (root->getNext() == PlanState::ADVANCED) {
        auto [tag, val] = accessor->getViewOfValue();
        ASSERT_EQ(tag, value::TypeTags::NumberInt32);
        results.push_back(value::bitcastTo<int32_t>(val));
    }
    root->close();
    assertProducersHoldNoLocks();

    // Every document must be returned exactly once, in no particular order.
    std::sort(results.begin(), results.end());
    std::vector<int> expected;
    for (int i = 0; i < kNumDocs; ++i) {
        expected.push_back(i);
    }
    ASSERT_EQ(results, expected);
    ASSERT_GTE(actualDop(*root), 2);
}

// Regression pin for the boundary-yield lifecycle: producers must actually yield their
// resources between batches, or an idle producer holds its locks and read ticket while parked.
TEST_F(ExchangeGatherTest, ProducersYieldResourcesBetweenBatches) {
    createCollection(_nss, makeDocs());
    MultipleCollectionAccessor mca(
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), _nss, AcquisitionPrerequisites::kRead),
                          MODE_IS));
    attachCollectionAcquisition(mca);
    const auto uuid = mca.getMainCollection()->uuid();

    resetYieldPolicy();
    auto aSlot = generateSlotId();
    auto root = makeParallelScan(uuid, _nss.dbName(), {"a"}, {aSlot}, getYieldPolicy());
    auto ctx = makeCompileCtx();
    auto* accessor = prepareTree(ctx.get(), root.get(), aSlot);
    exhaustStage(root.get(), accessor);

    // saveState() bumps the yields counter, and producers only saveState when yielding.
    auto stats = root->getStats(true /* includeDebugInfo */);
    ASSERT_GTE(stats->debugInfo["actualDop"].numberLong(), 2);
    long long yields = 0;
    for (const auto& producerStats : stats->children) {
        yields += producerStats->common.yields;
    }
    ASSERT_GT(yields, 0) << "producers never yielded their resources between batches";
    root->close();
    assertProducersHoldNoLocks();
}

// Each namespace in the producers' MultipleCollectionAccessor must map to its own collection: the
// main one, a secondary, the main one listed again as a secondary, and a missing secondary.
void ExchangeGatherTest::runParallelScanWithSecondaries(bool scanSecondary) {
    constexpr int kMainTag = 1;
    constexpr int kSecondaryTag = 2;
    const auto secondaryNss =
        NamespaceString::createNamespaceString_forTest(_nss.dbName(), "exchange_gather_secondary");
    const auto missingNss =
        NamespaceString::createNamespaceString_forTest(_nss.dbName(), "exchange_gather_missing");
    createCollection(_nss, makeDocs(kMainTag));
    createCollection(secondaryNss, makeDocs(kSecondaryTag));

    CollectionAcquisitionRequests requests;
    for (const auto& nss : {_nss, secondaryNss, missingNss}) {
        requests.push_back(CollectionAcquisitionRequest::fromOpCtx(
            operationContext(), nss, AcquisitionPrerequisites::kRead));
    }
    auto acquisitions =
        makeAcquisitionMap(acquireCollections(operationContext(), requests, MODE_IS));
    ASSERT_FALSE(acquisitions.at(missingNss).exists());
    CollectionOrViewAcquisitionMap secondaries;
    for (const auto& [nss, acq] : acquisitions) {
        secondaries.emplace(nss, CollectionOrViewAcquisition(CollectionAcquisition(acq)));
    }
    MultipleCollectionAccessor mca(
        CollectionOrViewAcquisition(CollectionAcquisition(acquisitions.at(_nss))),
        secondaries,
        /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);
    attachCollectionAcquisition(mca);

    const auto& scanned = acquisitions.at(scanSecondary ? secondaryNss : _nss);
    const int expectedTag = scanSecondary ? kSecondaryTag : kMainTag;

    auto aSlot = generateSlotId();
    auto cSlot = generateSlotId();
    resetYieldPolicy();
    auto root = makeParallelScan(
        scanned.uuid(), _nss.dbName(), {"a", "c"}, {aSlot, cSlot}, getYieldPolicy());
    auto ctx = makeCompileCtx();
    auto accessors = prepareTree(ctx.get(), root.get(), value::SlotVector{aSlot, cSlot});
    // A failed producer acquisition falls back to single-threaded, which would hide a bad mapping.
    ASSERT_GTE(actualDop(*root), 2) << "the producers could not acquire the collections";

    std::vector<int> results;
    while (root->getNext() == PlanState::ADVANCED) {
        auto [aTag, aVal] = accessors[0]->getViewOfValue();
        auto [cTag, cVal] = accessors[1]->getViewOfValue();
        ASSERT_EQ(aTag, value::TypeTags::NumberInt32);
        ASSERT_EQ(cTag, value::TypeTags::NumberInt32);
        ASSERT_EQ(value::bitcastTo<int32_t>(cVal), expectedTag);
        results.push_back(value::bitcastTo<int32_t>(aVal));
    }
    root->close();
    assertProducersHoldNoLocks();

    std::sort(results.begin(), results.end());
    std::vector<int> expected(kNumDocs);
    std::iota(expected.begin(), expected.end(), 0);
    ASSERT_EQ(results, expected);
}

TEST_F(ExchangeGatherTest, ParallelScanOfSecondaryCollection) {
    runParallelScanWithSecondaries(/*scanSecondary=*/true);
}

TEST_F(ExchangeGatherTest, ParallelScanOfMainCollectionAlsoSecondary) {
    runParallelScanWithSecondaries(/*scanSecondary=*/false);
}

// A producer that fails to prepare is only detected in open(), after the parent has taken our
// accessors in its own prepare(): the single-threaded fallback must serve every row through them.
TEST_F(ExchangeGatherTest, ProducerPreparationFailureFallsBackToSingleThreaded) {
    BSONArrayBuilder rows;
    std::vector<int32_t> expected;
    for (int32_t i = 1; i <= 8; ++i) {
        rows.append(BSON_ARRAY(i << i * 10));
        expected.push_back(i);
    }
    auto [scanSlots, scanStage] = generateVirtualScanMulti(2, rows.arr());
    auto failures = std::make_shared<std::atomic<int>>(0);
    // dop (4) is lower than the number of input rows (8), so the producers are created.
    auto stage = makeExchangeGather(
        std::make_unique<FailProducerStage>(std::move(scanStage), failures), scanSlots, 4);

    auto ctx = makeCompileCtx();
    stage->attachToOperationContext(operationContext());
    stage->prepare(*ctx);
    std::vector<value::SlotAccessor*> accessors;
    for (auto slot : scanSlots) {
        accessors.push_back(stage->getAccessor(*ctx, slot));
    }
    stage->open(false);
    ASSERT_GT(failures->load(), 0) << "no producer tried to prepare its plan";
    ASSERT_EQ(actualDop(*stage), 1);

    std::vector<int32_t> results;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [aTag, aVal] = accessors[0]->getViewOfValue();
        auto [bTag, bVal] = accessors[1]->getViewOfValue();
        ASSERT_EQ(aTag, value::TypeTags::NumberInt32);
        ASSERT_EQ(bTag, value::TypeTags::NumberInt32);
        // Both slots must come from the same row.
        ASSERT_EQ(value::bitcastTo<int32_t>(bVal), value::bitcastTo<int32_t>(aVal) * 10);
        results.push_back(value::bitcastTo<int32_t>(aVal));
    }
    stage->close();
    assertProducersHoldNoLocks();

    std::sort(results.begin(), results.end());
    ASSERT_EQ(results, expected);
}

// If the consumer is interrupted while waiting for its producers to prepare, open() must fail with
// the interruption instead of treating it as a producer failure and running single-threaded.
TEST_F(ExchangeGatherTest, InterruptionWhilePreparingProducersIsPropagated) {
    auto [scanSlot, scanStage] =
        generateVirtualScan(BSON_ARRAY(1 << 2 << 3 << 4 << 5 << 6 << 7 << 8));
    auto failures = std::make_shared<std::atomic<int>>(0);
    // dop (4) is lower than the number of input elements (8), so the producers are created.
    auto stage =
        makeExchangeGather(std::make_unique<FailProducerStage>(std::move(scanStage), failures),
                           value::SlotVector{scanSlot},
                           4);

    auto* serviceContext = getServiceContext();
    Status openStatus = Status::OK();
    std::vector<std::string> producerLocks;
    // Killing the fixture's OperationContext would break the rest of the test, so the query runs
    // on its own.
    stdx::thread queryThread([&] {
        Client::initThread("ExchangeGatherQuery", serviceContext->getService());
        auto queryOpCtx = cc().makeOperationContext();
        auto ctx = makeCompileCtx();
        stage->attachToOperationContext(queryOpCtx.get());
        stage->prepare(*ctx);
        {
            ClientLock lk(&cc());
            serviceContext->killOperation(lk, queryOpCtx.get(), ErrorCodes::Interrupted);
        }
        try {
            stage->open(false);
        } catch (const DBException& ex) {
            openStatus = ex.toStatus();
        }
        stage->close();
        producerLocks = locksHeldByProducers();
        stage->detachFromOperationContext();
    });
    queryThread.join();

    ASSERT_EQ(openStatus, ErrorCodes::Interrupted);
    ASSERT_TRUE(producerLocks.empty()) << "producers still hold locks after close()";
}

// A plan that is prepared but never opened (e.g. by a queryPlanner explain) can be destroyed with
// its PlanExecutor while its producers are still preparing. The executor must destruct the plan
// ensuring that shared objects are kept alive until its users have been closed.
TEST_F(ExchangeGatherTest, ConsumerYieldPolicyDestroyedWhileProducersArePreparing) {
    // The executor needs a main collection, though the plan doesn't read it.
    createCollection(_nss, makeDocs());
    MultipleCollectionAccessor mca(
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), _nss, AcquisitionPrerequisites::kRead),
                          MODE_IS));
    auto yieldPolicy = PlanYieldPolicySBE::make(operationContext(),
                                                PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                &operationContext()->fastClockSource(),
                                                0,
                                                Milliseconds::zero());

    auto [scanSlot, scanStage] =
        generateVirtualScan(BSON_ARRAY(1 << 2 << 3 << 4 << 5 << 6 << 7 << 8));
    // dop (4) is lower than the number of input elements (8), so the producers are created.
    auto gather = std::make_unique<ExchangeGather>(std::move(scanStage),
                                                   value::SlotVector{scanSlot},
                                                   /*dop=*/4,
                                                   yieldPolicy.get(),
                                                   kEmptyPlanNodeId);
    auto* gatherPtr = gather.get();
    // The fail point can't be interrupted, and the ExchangeGather waits for its producers when it
    // is destroyed: release them once the executor has started destroying the plan tree, i.e. after
    // whatever it destroys before the tree and before the ExchangeGather itself.
    boost::optional<FailPointEnableBlock> hangPreparation;
    hangPreparation.emplace("hangExchangeGatherProducerPreparation");
    auto root =
        std::make_unique<OnDestroyStage>(std::move(gather), [&] { hangPreparation.reset(); });

    auto ctx = makeCompileCtx();
    root->attachToOperationContext(operationContext());
    root->prepare(*ctx);
    const FailPoint::EntryCountT dop = actualDop(*gatherPtr);
    ASSERT_GTE(dop, 2);

    // A plan that is prepared but never opened, as for a queryPlanner explain.
    sbe::plan_ranker::CandidatePlan plan{
        .root = std::move(root),
        .data = {.stageData = stage_builder::PlanStageData{
                     stage_builder::Environment{std::make_unique<RuntimeEnvironment>()},
                     std::make_shared<stage_builder::PlanStageStaticData>()}}};
    auto exec = std::make_unique<PlanExecutorSBE>(operationContext(),
                                                  /*cq=*/nullptr,
                                                  std::move(plan),
                                                  /*returnOwnedBson=*/false,
                                                  _nss,
                                                  /*isOpen=*/false,
                                                  std::move(yieldPolicy),
                                                  /*cachedPlanHash=*/boost::none,
                                                  /*remoteCursors=*/nullptr,
                                                  /*remoteExplains=*/nullptr,
                                                  /*classicRuntimePlannerStage=*/nullptr,
                                                  mca);

    // Every producer is about to prepare its plan.
    hangPreparation->wait(dop);
    // Destroy the executor that in turns destroys plan and yieldPolicy.
    exec.reset();
    ASSERT_FALSE(hangPreparation);
    assertProducersHoldNoLocks();
}

TEST_F(ExchangeGatherTest, GathersAllValuesWithFilter) {
    auto makeStageFn = [this](value::SlotId scanSlot, std::unique_ptr<PlanStage> scanStage) {
        // Build a FilterStage whose filter expression is "mod(scanSlot, 2) == 0", so only the even
        // values reach the ExchangeGather.
        auto filter = makeS<FilterStage<false>>(
            std::move(scanStage),
            makeE<EPrimBinary>(
                EPrimBinary::eq,
                makeE<EFunction>(EFn::kMod,
                                 makeEs(makeE<EVariable>(scanSlot),
                                        makeE<EConstant>(value::TypeTags::NumberInt32,
                                                         value::bitcastFrom<int32_t>(2)))),
                makeE<EConstant>(value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(0))),
            kEmptyPlanNodeId);

        // dop (3) is lower than the number of input elements (5), so VirtualScanStage will split
        // the source data into a (2) + (2) + (1) parallel sources.
        auto stage = makeExchangeGather(std::move(filter), value::SlotVector{scanSlot}, 3);
        return std::make_pair(scanSlot, std::move(stage));
    };

    auto [inputTag, inputVal] = stage_builder::makeValue(BSON_ARRAY(1 << 2 << 3 << 4 << 5));

    auto ctx = makeCompileCtx();
    value::TagValueOwned resultsOwned =
        value::TagValueOwned::fromRaw(runTest(ctx.get(), inputTag, inputVal, makeStageFn));

    // Order of values is non-deterministic, convert Array values into Set values.
    value::TagValueOwned resultsSetOwned = value::TagValueOwned::fromRaw(
        value::makeNewInternalHashSet(resultsOwned.tag(), resultsOwned.value()));
    value::TagValueOwned expectedOwned =
        value::TagValueOwned::fromRaw(stage_builder::makeValue(BSON_ARRAY(2 << 4)));
    value::TagValueOwned expectedSetOwned = value::TagValueOwned::fromRaw(
        value::makeNewInternalHashSet(expectedOwned.tag(), expectedOwned.value()));
    ASSERT_SBE_VALUE_EQ(resultsSetOwned.tag(),
                        resultsSetOwned.value(),
                        expectedSetOwned.tag(),
                        expectedSetOwned.value());
}

// A producer that fails with ExceededMemoryLimit fails the whole operation, and closing the stage
// afterwards does not hang. The failure is injected, since the hand-over from the producer thread
// is under test, not the tracker.
TEST_F(ExchangeGatherTest, ProducerExceedingTheMemoryLimitFailsTheOperation) {
    auto [scanSlot, scanStage] =
        generateVirtualScan(BSON_ARRAY(1 << 2 << 3 << 4 << 5 << 6 << 7 << 8));
    auto filter = makeS<FilterStage<false>>(
        std::move(scanStage),
        makeE<EFail>(ErrorCodes::ExceededMemoryLimit, "the producer ran out of memory"),
        kEmptyPlanNodeId);
    auto stage = makeExchangeGather(std::move(filter), value::SlotVector{scanSlot}, 4);

    auto ctx = makeCompileCtx();
    prepareTree(ctx.get(), stage.get(), scanSlot);
    // The failure must come from producer threads, not the single-threaded fallback.
    ASSERT_EQ(stage->getStats(/*includeDebugInfo=*/true)->debugInfo["actualDop"].numberLong(), 4);

    Timer timer;
    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::ExceededMemoryLimit);
    // The stage can be closed without hanging on the other producers.
    stage->close();
    ASSERT_LT(timer.elapsed(), Seconds(10));
    assertProducersHoldNoLocks();
}

// A producer that fails to open its plan has re-acquired the locks it yielded after preparing, and
// skips the yield that ends a successful open. It must release them anyway: the plan is closed or
// reopened later, possibly while the consumer has yielded its own locks.
TEST_F(ExchangeGatherTest, ProducerOpenFailureDoesNotKeepLocks) {
    createCollection(_nss, makeDocs());
    MultipleCollectionAccessor mca(
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), _nss, AcquisitionPrerequisites::kRead),
                          MODE_IS));
    attachCollectionAcquisition(mca);
    const auto uuid = mca.getMainCollection()->uuid();

    // The policy must be created after acquiring, or it is downgraded to INTERRUPT_ONLY and the
    // stage runs single-threaded.
    resetYieldPolicy();
    // The scan keeps the producer's acquisition, and so its locks, alive for as long as the plan.
    auto aSlot = generateSlotId();
    auto scan = makeS<ScanStage>(uuid,
                                 _nss.dbName(),
                                 /*recordSlot=*/boost::none,
                                 /*recordIdSlot=*/boost::none,
                                 /*snapshotIdSlot=*/boost::none,
                                 /*indexIdentSlot=*/boost::none,
                                 /*indexKeySlot=*/boost::none,
                                 /*indexKeyPatternSlot=*/boost::none,
                                 std::vector<std::string>{"a"},
                                 value::SlotVector{aSlot},
                                 /*minRecordIdSlot=*/boost::none,
                                 /*maxRecordIdSlot=*/boost::none,
                                 /*forward=*/true,
                                 /*yieldPolicy=*/nullptr,
                                 kEmptyPlanNodeId,
                                 /*scanOpenCallback=*/nullptr,
                                 /*participateInTrialRunTracking=*/false);
    auto failures = std::make_shared<std::atomic<int>>(0);
    auto root =
        makeS<ExchangeGather>(std::make_unique<FailProducerStage>(
                                  std::move(scan), failures, FailProducerStage::FailIn::kOpen),
                              value::SlotVector{aSlot},
                              /*dop=*/4,
                              getYieldPolicy(),
                              kEmptyPlanNodeId,
                              /*participateInTrialRunTracking=*/false);

    auto ctx = makeCompileCtx();
    // prepareTree() opens the plan after preparing it.
    ASSERT_THROWS_CODE(
        prepareTree(ctx.get(), root.get(), aSlot), DBException, ErrorCodes::InternalError);
    ASSERT_EQ(failures->load(), 1);
    ASSERT_GTE(actualDop(*root), 2) << "the producers could not acquire the collection";

    // open() has waited for every producer to be done, so none of them may hold a lock now, before
    // close() gets a chance to release anything.
    assertProducersHoldNoLocks();
    root->close();
}

// A producer that fails in the middle of a batch skips the yield that ends a successful one. It
// must release its locks anyway, without waiting for close(): the consumer may yield its own locks
// before closing the plan, or keep the failed plan around for a while.
TEST_F(ExchangeGatherTest, ProducerGetNextFailureDoesNotKeepLocks) {
    createCollection(_nss, makeDocs());
    MultipleCollectionAccessor mca(
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), _nss, AcquisitionPrerequisites::kRead),
                          MODE_IS));
    attachCollectionAcquisition(mca);
    const auto uuid = mca.getMainCollection()->uuid();

    // The policy must be created after acquiring, or it is downgraded to INTERRUPT_ONLY and the
    // stage runs single-threaded.
    resetYieldPolicy();
    // The scan keeps the producer's acquisition, and so its locks, alive for as long as the plan.
    auto aSlot = generateSlotId();
    auto scan = makeS<ScanStage>(uuid,
                                 _nss.dbName(),
                                 /*recordSlot=*/boost::none,
                                 /*recordIdSlot=*/boost::none,
                                 /*snapshotIdSlot=*/boost::none,
                                 /*indexIdentSlot=*/boost::none,
                                 /*indexKeySlot=*/boost::none,
                                 /*indexKeyPatternSlot=*/boost::none,
                                 std::vector<std::string>{"a"},
                                 value::SlotVector{aSlot},
                                 /*minRecordIdSlot=*/boost::none,
                                 /*maxRecordIdSlot=*/boost::none,
                                 /*forward=*/true,
                                 /*yieldPolicy=*/nullptr,
                                 kEmptyPlanNodeId,
                                 /*scanOpenCallback=*/nullptr,
                                 /*participateInTrialRunTracking=*/false);
    // Every producer fails on its first row.
    auto filter =
        makeS<FilterStage<false>>(std::move(scan),
                                  makeE<EFail>(ErrorCodes::InternalError, "the producer failed"),
                                  kEmptyPlanNodeId);
    auto root = makeS<ExchangeGather>(std::move(filter),
                                      value::SlotVector{aSlot},
                                      /*dop=*/4,
                                      getYieldPolicy(),
                                      kEmptyPlanNodeId,
                                      /*participateInTrialRunTracking=*/false);

    auto ctx = makeCompileCtx();
    prepareTree(ctx.get(), root.get(), aSlot);
    ASSERT_GTE(actualDop(*root), 2) << "the producers could not acquire the collection";

    ASSERT_THROWS_CODE(root->getNext(), DBException, ErrorCodes::InternalError);
    // The other producers may still be failing on their own threads, but none of them must be left
    // holding the global lock once they are done.
    ASSERT_TRUE(waitForProducersToReleaseTheGlobalLock(Seconds(10)))
        << "a producer kept the global lock after failing";
    root->close();
}

// A producer that fails in the middle of a batch skips the yield that ends a successful one, so it
// still holds the locks of its own acquisitions. Closing the stage must release them anyway, even
// if the plan itself is not destroyed yet.
TEST_F(ExchangeGatherTest, ProducerFailureDoesNotKeepLocksAfterClose) {
    createCollection(_nss, makeDocs());
    MultipleCollectionAccessor mca(
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), _nss, AcquisitionPrerequisites::kRead),
                          MODE_IS));
    attachCollectionAcquisition(mca);
    const auto uuid = mca.getMainCollection()->uuid();

    // The policy must be created after acquiring, or it is downgraded to INTERRUPT_ONLY and the
    // stage runs single-threaded.
    resetYieldPolicy();
    // The scan keeps the producer's acquisition, and so its locks, alive for as long as the plan.
    auto aSlot = generateSlotId();
    auto scan = makeS<ScanStage>(uuid,
                                 _nss.dbName(),
                                 /*recordSlot=*/boost::none,
                                 /*recordIdSlot=*/boost::none,
                                 /*snapshotIdSlot=*/boost::none,
                                 /*indexIdentSlot=*/boost::none,
                                 /*indexKeySlot=*/boost::none,
                                 /*indexKeyPatternSlot=*/boost::none,
                                 std::vector<std::string>{"a"},
                                 value::SlotVector{aSlot},
                                 /*minRecordIdSlot=*/boost::none,
                                 /*maxRecordIdSlot=*/boost::none,
                                 /*forward=*/true,
                                 /*yieldPolicy=*/nullptr,
                                 kEmptyPlanNodeId,
                                 /*scanOpenCallback=*/nullptr,
                                 /*participateInTrialRunTracking=*/false);
    auto filter =
        makeS<FilterStage<false>>(std::move(scan),
                                  makeE<EFail>(ErrorCodes::InternalError, "the producer failed"),
                                  kEmptyPlanNodeId);
    auto root = makeS<ExchangeGather>(std::move(filter),
                                      value::SlotVector{aSlot},
                                      /*dop=*/4,
                                      getYieldPolicy(),
                                      kEmptyPlanNodeId,
                                      /*participateInTrialRunTracking=*/false);

    auto ctx = makeCompileCtx();
    prepareTree(ctx.get(), root.get(), aSlot);
    ASSERT_GTE(actualDop(*root), 2) << "the producers could not acquire the collection";

    ASSERT_THROWS_CODE(root->getNext(), DBException, ErrorCodes::InternalError);
    root->close();
    assertProducersHoldNoLocks();
}

TEST_F(ExchangeGatherTest, GathersMultipleSlotsTogether) {
    auto makeStageFn = [this](value::SlotVector scanSlots, std::unique_ptr<PlanStage> scanStage) {
        // dop (2) is lower than the number of input elements (3), so VirtualScanStage will split
        // the source data into a (2) + (1) parallel sources.
        auto stage = makeExchangeGather(std::move(scanStage), scanSlots, 2);
        return std::make_pair(scanSlots, std::move(stage));
    };

    auto rows = BSON_ARRAY(BSON_ARRAY(1 << 10) << BSON_ARRAY(2 << 20) << BSON_ARRAY(3 << 30));
    auto [inputTag, inputVal] = stage_builder::makeValue(rows);

    // Each subarray must stay grouped together in the output: ExchangeGather must route every
    // exposed slot through the same producer index on every call to getNext().
    // Order of values is non-deterministic, convert Array values into Set values.
    value::TagValueOwned resultsOwned = value::TagValueOwned::fromRaw(
        runTestMulti(2 /* numInputSlots */, inputTag, inputVal, makeStageFn));

    value::TagValueOwned resultsSetOwned = value::TagValueOwned::fromRaw(
        value::makeNewInternalHashSet(resultsOwned.tag(), resultsOwned.value()));
    value::TagValueOwned expectedOwned =
        value::TagValueOwned::fromRaw(stage_builder::makeValue(rows));
    value::TagValueOwned expectedSetOwned = value::TagValueOwned::fromRaw(
        value::makeNewInternalHashSet(expectedOwned.tag(), expectedOwned.value()));
    ASSERT_SBE_VALUE_EQ(resultsSetOwned.tag(),
                        resultsSetOwned.value(),
                        expectedSetOwned.tag(),
                        expectedSetOwned.value());
}

TEST_F(ExchangeGatherTest, WorkerThreadsAreReusedAcrossQueries) {
    auto makeStageFn = [this](value::SlotId scanSlot, std::unique_ptr<PlanStage> scanStage) {
        auto stage = makeExchangeGather(std::move(scanStage), value::SlotVector{scanSlot}, 3);
        return std::make_pair(scanSlot, std::move(stage));
    };

    auto runOnce = [&] {
        auto [inputTag, inputVal] = stage_builder::makeValue(BSON_ARRAY(1 << 2 << 3 << 4 << 5));
        auto ctx = makeCompileCtx();
        value::TagValueOwned results =
            value::TagValueOwned::fromRaw(runTest(ctx.get(), inputTag, inputVal, makeStageFn));
    };

    auto& pool = ExchangeWorkerPool::get(operationContext()->getServiceContext());

    runOnce();
    // The three producers gave their threads back to the pool once the plan was destroyed.
    size_t createdAfterFirstRun = pool.createdCount();
    ASSERT_GTE(createdAfterFirstRun, 3u);
    ASSERT_GTE(pool.idleCount(), 3u);

    // The second query reuses those threads instead of creating new ones.
    runOnce();
    ASSERT_EQ(pool.createdCount(), createdAfterFirstRun);
}

// A cursor outlives the OperationContext of each getMore, and the producers stay leased in between.
// Only the main tracker moves between OperationContexts, so the accounting must carry on through
// the same budget and report to the running getMore's CurOp.
TEST_F(ExchangeGatherTest, MemoryTrackingContinuesAcrossGetMores) {
    unittest::ServerParameterGuard featureFlag{"featureFlagQueryMemoryTracking", true};
    // Pin the pool's cap, so the producers are always leased.
    unittest::ServerParameterGuard maxWorkers{"internalQuerySBEExchangeMaxWorkers", 64};
    QueryKnobGuardForTest syncChunk{
        operationContext(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    QueryKnobGuardForTest curOpChunk{
        operationContext(), "internalQueryMaxWriteToCurOpMemoryUsageBytes", 1};

    auto [scanSlot, scanStage] =
        generateVirtualScan(BSON_ARRAY(1 << 2 << 3 << 4 << 5 << 6 << 7 << 8));
    auto stage = makeExchangeGather(std::move(scanStage), value::SlotVector{scanSlot}, 4);
    auto ctx = makeCompileCtx();
    auto* accessor = prepareTree(ctx.get(), stage.get(), scanSlot);

    // Fail if the stage fell back to one thread, which would test nothing.
    ASSERT_EQ(stage->getStats(/*includeDebugInfo=*/true)->debugInfo["actualDop"].numberLong(), 4);

    std::vector<int32_t> results;
    auto consume = [&] {
        auto [tag, val] = accessor->getViewOfValue();
        ASSERT_EQ(tag, value::TypeTags::NumberInt32);
        results.push_back(value::bitcastTo<int32_t>(val));
    };

    // First getMore.
    for (int i = 0; i < 3; i++) {
        ASSERT_EQ(stage->getNext(), PlanState::ADVANCED);
        consume();
    }
    auto tracker = OperationMemoryUsageTracker::getOwningIfExists(operationContext());
    ASSERT_TRUE(tracker);
    // The producers are leased, so the operation is on a shared budget.
    auto budget = tracker->getOrCreateSharedBudget(operationContext());
    ASSERT_EQ(budget->leases(), 4);
    // Producers charge nothing yet, so the budget only sees what this test charges.
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);
    tracker->add(100);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 100);
    ASSERT_EQ(CurOp::get(operationContext())->getInUseTrackedMemoryBytes(), 100);

    // Between getMores the stage and the tracker leave the OperationContext.
    stage->saveState();
    stage->detachFromOperationContext();
    auto stashed = OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(operationContext());
    ASSERT_EQ(stashed, tracker);

    // Second getMore, on a new OperationContext of another Client.
    auto getMoreClient = getServiceContext()->getService()->makeClient("getMore");
    AlternativeClientRegion acr(getMoreClient);
    auto getMoreOpCtx = cc().makeOperationContext();
    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(getMoreOpCtx.get(), std::move(stashed));
    {
        boost::optional<Lock::GlobalLock> globalLock;
        globalLock.emplace(getMoreOpCtx.get(), MODE_IS);
        stage->attachToOperationContext(getMoreOpCtx.get());
        stage->restoreState();

        // Same budget, still counting the earlier charge.
        ASSERT_EQ(tracker->getOrCreateSharedBudget(getMoreOpCtx.get()), budget);
        ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 100);

        while (stage->getNext() == PlanState::ADVANCED) {
            consume();
        }
        // New charges are reported to the running getMore's CurOp.
        tracker->add(50);
        ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 150);
        ASSERT_EQ(CurOp::get(getMoreOpCtx.get())->getInUseTrackedMemoryBytes(), 150);
        ASSERT_EQ(CurOp::get(getMoreOpCtx.get())->getPeakTrackedMemoryBytes(), 150);
        tracker->add(-150);
        ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);

        stage->close();
        assertProducersHoldNoLocks();
        stage->detachFromOperationContext();

        // The stage outlives this OperationContext, so the tracker must not stay attached.
        stashed = OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(getMoreOpCtx.get());
    }
    std::sort(results.begin(), results.end());
    ASSERT_EQ(results, (std::vector<int32_t>{1, 2, 3, 4, 5, 6, 7, 8}));
}

// Reopening after a partial consumption must not expose rows (or EOF markers) left in the ready
// queue by the previous execution, which would show up as duplicated results.
TEST_F(ExchangeGatherTest, ReopenAfterPartialConsumptionDoesNotReturnStaleRows) {
    for (bool closeBeforeReopen : {true, false}) {
        auto [scanSlot, scanStage] =
            generateVirtualScan(BSON_ARRAY(1 << 2 << 3 << 4 << 5 << 6 << 7 << 8));
        // dop (4) is lower than the number of input elements (8): every producer gets 2 rows.
        auto stage = makeExchangeGather(std::move(scanStage), value::SlotVector{scanSlot}, 4);

        auto ctx = makeCompileCtx();
        auto* accessor = prepareTree(ctx.get(), stage.get(), scanSlot);

        // Consume a single row, leaving the producers' results in the ready queue.
        ASSERT_EQ(stage->getNext(), PlanState::ADVANCED);
        // Give every producer the time to push its (now stale) result.
        sleepmillis(100);

        if (closeBeforeReopen) {
            stage->close();
            assertProducersHoldNoLocks();
            stage->open(false);
        } else {
            stage->open(true);
        }

        std::vector<int32_t> results;
        while (stage->getNext() == PlanState::ADVANCED) {
            auto [tag, val] = accessor->getViewOfValue();
            ASSERT_EQ(tag, value::TypeTags::NumberInt32);
            results.push_back(value::bitcastTo<int32_t>(val));
        }
        std::sort(results.begin(), results.end());

        ASSERT_EQ(results, (std::vector<int32_t>{1, 2, 3, 4, 5, 6, 7, 8}))
            << "closeBeforeReopen: " << closeBeforeReopen;

        stage->close();
        assertProducersHoldNoLocks();
    }
}

// A closed producer gives its locks back like an idle one, so reopening the plan must bring them
// back, and restore the plan that close() saved, before scanning the collection again.
TEST_F(ExchangeGatherTest, ReopenAfterCloseRestoresTheProducersResources) {
    createCollection(_nss, makeDocs());
    MultipleCollectionAccessor mca(
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), _nss, AcquisitionPrerequisites::kRead),
                          MODE_IS));
    attachCollectionAcquisition(mca);
    const auto uuid = mca.getMainCollection()->uuid();

    resetYieldPolicy();
    auto aSlot = generateSlotId();
    auto root = makeParallelScan(uuid, _nss.dbName(), {"a"}, {aSlot}, getYieldPolicy());
    auto ctx = makeCompileCtx();
    auto* accessor = prepareTree(ctx.get(), root.get(), aSlot);
    ASSERT_GTE(actualDop(*root), 2) << "the producers could not acquire the collection";

    // Close after a partial consumption, so that the producers have open cursors to drop.
    ASSERT_EQ(root->getNext(), PlanState::ADVANCED);
    root->close();
    assertProducersHoldNoLocks();

    root->open(false);
    ASSERT_EQ(exhaustStage(root.get(), accessor), static_cast<size_t>(kNumDocs));
    root->close();
    assertProducersHoldNoLocks();
}

// Destroying a running parallel plan without calling close() must not crash, hang or leak worker
// threads: the destructor is responsible for stopping the producers and returning them to the pool.
TEST_F(ExchangeGatherTest, DestroyWithoutCloseAfterOpen) {
    auto& pool = ExchangeWorkerPool::get(operationContext()->getServiceContext());

    {
        auto [scanSlot, scanStage] =
            generateVirtualScan(BSON_ARRAY(1 << 2 << 3 << 4 << 5 << 6 << 7 << 8));
        // dop (4) is lower than the number of input elements (8), so the query runs in parallel.
        auto stage = makeExchangeGather(std::move(scanStage), value::SlotVector{scanSlot}, 4);

        auto ctx = makeCompileCtx();
        prepareTree(ctx.get(), stage.get(), scanSlot);
        // The producers have been started by open(); destroy the plan right away, without
        // consuming any row and without calling close().
    }

    // All the producers must have given their threads back to the pool.
    ASSERT_GTE(pool.createdCount(), 4u);
    ASSERT_GTE(pool.idleCount(), 4u);
}

TEST_F(ExchangeGatherTest, DestroyWithoutCloseAfterPartialConsumption) {
    {
        auto [scanSlot, scanStage] =
            generateVirtualScan(BSON_ARRAY(1 << 2 << 3 << 4 << 5 << 6 << 7 << 8));
        auto stage = makeExchangeGather(std::move(scanStage), value::SlotVector{scanSlot}, 4);

        auto ctx = makeCompileCtx();
        prepareTree(ctx.get(), stage.get(), scanSlot);
        ASSERT_EQ(stage->getNext(), PlanState::ADVANCED);
        // Let the producers fill the ready queue, then destroy without close().
        sleepmillis(100);
    }
}

TEST_F(ExchangeGatherTest, MultithreadedQueryCanBeCancelled) {
    // The virtual scan input has enough entries to support a 4-level DoP.
    setupAndCancelInfiniteQuery(BSON_ARRAY(1 << 2 << 3 << 4 << 5 << 6 << 7 << 8));
}

TEST_F(ExchangeGatherTest, SingleThreadedFallbackQueryCanBeCancelled) {
    // The virtual scan input has less entries than the requested DoP, so this query will run in a
    // single thread.
    setupAndCancelInfiniteQuery(BSON_ARRAY(1 << 2));
}

TEST_F(ExchangeGatherTest, MultithreadedQueryCanTimeOut) {
    // The virtual scan input has enough entries to support a 4-level DoP.
    setupAndTimeoutInfiniteQuery(BSON_ARRAY(1 << 2 << 3 << 4 << 5 << 6 << 7 << 8));
}

TEST_F(ExchangeGatherTest, SingleThreadedFallbackQueryCanTimeout) {
    // The virtual scan input has less entries than the requested DoP, so this query will run in a
    // single thread.
    setupAndTimeoutInfiniteQuery(BSON_ARRAY(1 << 2));
}

// The consumer thread holds the global lock, and the producers need to take it in the same mode. If
// another operation queues a conflicting request in the meantime, new requests from the producers
// are queued behind it. The consumer must then release its own lock while waiting for the
// producers, otherwise the query, its producers and the other operation would deadlock.
void ExchangeGatherTest::runConflictingLockTest(LockMode queryMode,
                                                LockMode conflictingMode,
                                                QueryPhase phase) {
    auto [scanSlot, scanStage] =
        generateVirtualScan(BSON_ARRAY(1 << 2 << 3 << 4 << 5 << 6 << 7 << 8));
    // dop (4) is lower than the number of input elements (8), so the query runs in parallel.
    auto stage = std::make_unique<ExchangeGather>(std::move(scanStage),
                                                  value::SlotVector{scanSlot},
                                                  /*dop=*/4,
                                                  getYieldPolicy(),
                                                  kEmptyPlanNodeId);

    auto* serviceContext = getServiceContext();
    // The raw OperationContext pointers are published before the matching notification is set, and
    // stay valid until the owning thread terminates.
    OperationContext* queryOpCtxPtr = nullptr;
    OperationContext* lockerOpCtxPtr = nullptr;
    // The query thread reaches each of these points, and then waits for the matching 'go' signal.
    Notification<void> prepared, goOpen, opened, goGetNext, drained, goClose;
    Notification<void> lockAcquired;
    Status queryStatus = Status::OK();
    std::vector<int32_t> results;
    std::vector<std::string> producerLocks;

    stdx::thread queryThread([&] {
        Client::initThread("ExchangeGatherQuery", serviceContext->getService());
        auto queryOpCtx = cc().makeOperationContext();
        queryOpCtxPtr = queryOpCtx.get();
        // The originating operation holds the locks through a collection acquisition, like a
        // regular query would. This is what allows the query to yield them.
        const bool isWrite = queryMode != MODE_IS;
        auto acquisition = acquireCollection(
            queryOpCtx.get(),
            CollectionAcquisitionRequest::fromOpCtx(
                queryOpCtx.get(),
                NamespaceString::createNamespaceString_forTest("test.exchangeGather"),
                isWrite ? AcquisitionPrerequisites::kWrite : AcquisitionPrerequisites::kRead),
            queryMode);
        // The yield policy of the fixture was created when no lock was held, so it can't yield.
        auto yieldPolicy = PlanYieldPolicySBE::make(queryOpCtx.get(),
                                                    PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                    serviceContext->getFastClockSource(),
                                                    0,
                                                    Milliseconds::zero());
        auto ctx = makeCompileCtx();
        stage->attachNewYieldPolicy(getYieldPolicy());
        yieldPolicy->registerPlan(stage.get());
        stage->attachToOperationContext(queryOpCtx.get());
        try {
            stage->prepare(*ctx);
            auto* accessor = stage->getAccessor(*ctx, scanSlot);
            prepared.set();
            goOpen.get();
            stage->open(false);
            opened.set();
            goGetNext.get();
            while (stage->getNext() == PlanState::ADVANCED) {
                auto [tag, val] = accessor->getViewOfValue();
                ASSERT_EQ(tag, value::TypeTags::NumberInt32);
                results.push_back(value::bitcastTo<int32_t>(val));
            }
        } catch (const DBException& ex) {
            queryStatus = ex.toStatus();
        }
        // Make sure the main thread never waits forever for a query that failed early.
        for (auto* n : {&prepared, &opened, &drained}) {
            if (!*n) {
                n->set();
            }
        }
        goClose.get();
        stage->close();
        producerLocks = locksHeldByProducers();
        stage.reset();
    });

    // Waits until the query reaches 'point', which must be reached promptly.
    auto waitFor = [&](Notification<void>& point) {
        ASSERT_TRUE(point.waitFor(operationContext(), Seconds(10)));
    };

    stdx::thread lockerThread;
    // Stands in for an operation that needs a lock conflicting with the one held by the query.
    auto startLocker = [&] {
        Notification<void> started;
        lockerThread = stdx::thread([&] {
            Client::initThread("ConflictingLocker", serviceContext->getService());
            auto opCtx = cc().makeOperationContext();
            lockerOpCtxPtr = opCtx.get();
            started.set();
            try {
                Lock::GlobalLock lock(opCtx.get(), conflictingMode);
                lockAcquired.set();
            } catch (const DBException&) {
                // Interrupted because the query never released its lock: reported below.
            }
        });
        started.get(operationContext());
        // Wait for the request to be queued behind the lock held by the query.
        Timer queueTimer;
        while (!shard_role_details::getLocker(lockerOpCtxPtr)->getWaitingResource().isValid()) {
            ASSERT_LT(queueTimer.elapsed(), Seconds(10));
            sleepmillis(1);
        }
        ASSERT_FALSE(lockAcquired);
    };

    // Runs the query up to the point where the conflicting request must be queued, queues it, and
    // then lets the query go on.
    waitFor(prepared);
    if (phase == QueryPhase::kOpen) {
        startLocker();
    }
    goOpen.set();
    if (phase != QueryPhase::kOpen) {
        waitFor(opened);
    }
    if (phase == QueryPhase::kGetNext) {
        startLocker();
    }
    goGetNext.set();
    if (phase == QueryPhase::kClose || phase == QueryPhase::kIdleQuery) {
        waitFor(drained);
        startLocker();
        if (phase == QueryPhase::kIdleQuery) {
            stage->detachFromOperationContext();
        }
    }
    goClose.set();

    // Must get the lock within a reasonable time. If not, a deadlock is the most likely cause.
    const bool acquired = lockAcquired.waitFor(operationContext(), Seconds(10));
    if (!acquired) {
        // Unblock every thread so that we can join them.
        for (auto* opCtx : {queryOpCtxPtr, lockerOpCtxPtr}) {
            ClientLock lk(opCtx->getClient());
            serviceContext->killOperation(lk, opCtx, ErrorCodes::Interrupted);
        }
    }
    lockerThread.join();
    queryThread.join();

    ASSERT_TRUE(acquired)
        << "the conflicting lock request could not be granted: deadlock? query mode "
        << modeName(queryMode) << ", conflicting mode " << modeName(conflictingMode) << ", phase "
        << static_cast<int>(phase);
    ASSERT_OK(queryStatus);
    std::sort(results.begin(), results.end());
    ASSERT_EQ(results, (std::vector<int32_t>{1, 2, 3, 4, 5, 6, 7, 8}));
    ASSERT_TRUE(producerLocks.empty()) << "producers still hold locks after close()";
}

TEST_F(ExchangeGatherTest, ConflictingLockRequestDoesNotDeadlockQuery) {
    using Phase = QueryPhase;
    for (auto phase : {Phase::kOpen, Phase::kGetNext, Phase::kClose, Phase::kIdleQuery}) {
        for (auto [queryMode, conflictingMode] :
             {std::pair{MODE_IX, MODE_S}, std::pair{MODE_IX, MODE_X}, std::pair{MODE_IS, MODE_X}}) {
            runConflictingLockTest(queryMode, conflictingMode, phase);
        }
    }
}

}  // namespace mongo::sbe
