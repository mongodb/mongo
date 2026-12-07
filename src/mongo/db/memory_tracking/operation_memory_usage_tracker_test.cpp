// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"

#include "mongo/db/client.h"
#include "mongo/db/exec/agg/mock_stage.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/memory_tracking/memory_usage_tracker.h"
#include "mongo/db/memory_tracking/shared_budget_scope.h"
#include "mongo/db/memory_tracking/shared_memory_budget.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/pipeline/document_source_mock.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/db/query/stage_memory_limit_knobs/knobs.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/memory_charging.h"

#include <tuple>

namespace mongo {
namespace {
using namespace std::literals::string_view_literals;

using GetNextResult = mongo::exec::agg::GetNextResult;

/**
 * This is a subclass of DocumentSourceMock that will track the memory of each document it produces,
 * and reset the in-use memory bytes to zero when EOF is reached.
 *
 * It is templatized to be able to track with either MemoryUsageTracker or SimpleMemoryUsageTracker.
 */
template <class Tracker>
class MockStageTracking : public mongo::exec::agg::MockStage {
public:
    static boost::intrusive_ptr<MockStageTracking<Tracker>> createForTest(
        std::deque<GetNextResult> results, const boost::intrusive_ptr<ExpressionContext>& expCtx);

private:
    MockStageTracking(std::deque<GetNextResult> results,
                      const boost::intrusive_ptr<ExpressionContext>& expCtx,
                      Tracker tracker)
        : mongo::exec::agg::MockStage{"mockedStage"sv, expCtx, std::move(results)},
          _tracker{std::move(tracker)} {}

    GetNextResult doGetNext() override {
        GetNextResult result = MockStage::doGetNext();
        if (result.isAdvanced()) {
            _tracker.add(result.getDocument().getApproximateSize());
        } else if (result.isEOF()) {
            _tracker.add(-_tracker.inUseTrackedMemoryBytes());
        }

        return result;
    }

    Tracker _tracker;
};

/**
 * Specialization for SimpleMemoryUsageTracker.
 */
template <>
boost::intrusive_ptr<MockStageTracking<SimpleMemoryUsageTracker>>
MockStageTracking<SimpleMemoryUsageTracker>::createForTest(
    std::deque<GetNextResult> results, const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    return new MockStageTracking(
        std::move(results),
        expCtx,
        OperationMemoryUsageTracker::createSimpleMemoryUsageTrackerForStage(*expCtx));
}

/**
 * Specialization for MemoryUsageTracker.
 */
template <>
boost::intrusive_ptr<MockStageTracking<MemoryUsageTracker>>
MockStageTracking<MemoryUsageTracker>::createForTest(
    std::deque<GetNextResult> results, const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    return new MockStageTracking(
        std::move(results),
        expCtx,
        OperationMemoryUsageTracker::createMemoryUsageTrackerForStage(*expCtx));
}

class OperationMemoryUsageTrackerTest : public AggregationContextFixture {
protected:
    std::pair<int64_t, int64_t> getCurOpMemoryStats() {
        OperationContext* opCtx = getExpCtx()->getOperationContext();
        CurOp* curOp = CurOp::get(opCtx);
        return {curOp->getInUseTrackedMemoryBytes(), curOp->getPeakTrackedMemoryBytes()};
    }

    /**
     * Given a function createMock() that produces a mock document source, create the source and
     * verify it tracks memory as expected, by checking the stats in the operation's CurOp instance.
     */
    template <typename F>
    void runTest(F createMock) {
        unittest::ServerParameterGuard featureFlagController("featureFlagQueryMemoryTracking",
                                                             true);
        // runTest verifies that the stage's memory usage reaches CurOp. The operation-wide
        // tracker latches its chunk size from this knob at creation and only writes to CurOp once
        // usage crosses it; each document stays below the 1MB default, so report every update.
        unittest::ServerParameterGuard chunkSizeGuard(
            "internalQueryMaxWriteToCurOpMemoryUsageBytes", 1);
        int64_t inUseTrackedMemBytes, peakTrackedMemBytes;

        std::tie(inUseTrackedMemBytes, peakTrackedMemBytes) = getCurOpMemoryStats();
        ASSERT_EQ(0, inUseTrackedMemBytes);
        ASSERT_EQ(0, peakTrackedMemBytes);

        std::deque<DocumentSource::GetNextResult> docs{
            Document{{"_id", 0}, {"a", 100}, {"b", "hello"sv}},
            Document{{"_id", 1}, {"a", 200}, {"b", "howareya"sv}},
            Document{{"_id", 2}, {"a", 300}, {"b", "goodbye"sv}},
        };
        auto mock = createMock(docs, getExpCtx());

        // Process the first document, and the memory usage should now be non-zero.
        ASSERT_TRUE(mock->getNext().isAdvanced());
        std::tie(inUseTrackedMemBytes, peakTrackedMemBytes) = getCurOpMemoryStats();
        ASSERT_GT(inUseTrackedMemBytes, 0);
        ASSERT_GT(peakTrackedMemBytes, 0);

        // At the second document, the memory usage should have increased.
        ASSERT_TRUE(mock->getNext().isAdvanced());
        int64_t prevTrackedMemBytes, prevPeakTrackedMemBytes;
        prevTrackedMemBytes = inUseTrackedMemBytes;
        prevPeakTrackedMemBytes = peakTrackedMemBytes;
        std::tie(inUseTrackedMemBytes, peakTrackedMemBytes) = getCurOpMemoryStats();
        ASSERT_GT(inUseTrackedMemBytes, prevTrackedMemBytes);
        ASSERT_GT(peakTrackedMemBytes, prevPeakTrackedMemBytes);

        // Third document, the memory usage should increase again
        ASSERT_TRUE(mock->getNext().isAdvanced());
        prevTrackedMemBytes = inUseTrackedMemBytes;
        prevPeakTrackedMemBytes = peakTrackedMemBytes;
        std::tie(inUseTrackedMemBytes, peakTrackedMemBytes) = getCurOpMemoryStats();
        ASSERT_GT(inUseTrackedMemBytes, prevTrackedMemBytes);
        ASSERT_GT(peakTrackedMemBytes, prevPeakTrackedMemBytes);

        // When we reach the end of the documents, current memory goes to zero, while the max used
        // remains the same.
        ASSERT_TRUE(mock->getNext().isEOF());
        prevTrackedMemBytes = inUseTrackedMemBytes;
        prevPeakTrackedMemBytes = peakTrackedMemBytes;
        std::tie(inUseTrackedMemBytes, peakTrackedMemBytes) = getCurOpMemoryStats();
        ASSERT_EQ(0, inUseTrackedMemBytes);
        ASSERT_EQ(prevPeakTrackedMemBytes, peakTrackedMemBytes);
    }
};

/**
 * Show that memory tracking works for a mock node that uses SimpleMemoryUsageTracker.
 */
TEST_F(OperationMemoryUsageTrackerTest, SimpleStageMemoryUsageAggregatedInOperationMemory) {
    runTest(MockStageTracking<SimpleMemoryUsageTracker>::createForTest);
}

/**
 * Show that memory tracking works for a mock node that uses MemoryUsageTracker.
 */
TEST_F(OperationMemoryUsageTrackerTest, StageMemoryUsageAggregatedInOperationMemory) {
    runTest(MockStageTracking<MemoryUsageTracker>::createForTest);
}

/**
 * Show that we don't aggregate operation memory stats in CurOp if the feature flag is off. In this
 * case the metrics will stay at zero and won't be reported.
 */
TEST_F(OperationMemoryUsageTrackerTest, CurOpStatsAreNotUpdatedIfFeatureFlagOff) {
    unittest::ServerParameterGuard featureFlagController("featureFlagQueryMemoryTracking", false);
    auto mock = MockStageTracking<SimpleMemoryUsageTracker>::createForTest(
        {Document{{"_id", 0}, {"a", 100}, {"b", "hello"sv}}}, getExpCtx());
    ASSERT_TRUE(mock->getNext().isAdvanced());

    int64_t inUseTrackedMemBytes, peakTrackedMemBytes;
    std::tie(inUseTrackedMemBytes, peakTrackedMemBytes) = getCurOpMemoryStats();
    ASSERT_EQ(inUseTrackedMemBytes, 0);
    ASSERT_EQ(peakTrackedMemBytes, 0);

    ASSERT_TRUE(mock->getNext().isEOF());
}

/**
 * Contexts that opt out of operation-wide memory tracking get standalone stage trackers: per-stage
 * limits still apply, but usage neither counts toward the per-operation limit nor reaches CurOp.
 */
TEST_F(OperationMemoryUsageTrackerTest, StageTrackersAreStandaloneWhenOperationTrackingExcluded) {
    unittest::ServerParameterGuard featureFlagController("featureFlagQueryMemoryTracking", true);
    unittest::ServerParameterGuard perOpLimit("internalQueryMaxMemoryUsageBytesPerOperation", 4);

    auto expCtx = getExpCtx();
    expCtx->setExcludeOperationMemoryTracking(true);

    auto assertStandalone = [&](auto tracker) {
        tracker.add(100);  // Exceeds the per-operation limit; a chained tracker would fail.
        ASSERT_TRUE(tracker.withinMemoryLimit(expCtx->getOperationContext()));

        int64_t inUseTrackedMemBytes, peakTrackedMemBytes;
        std::tie(inUseTrackedMemBytes, peakTrackedMemBytes) = getCurOpMemoryStats();
        ASSERT_EQ(inUseTrackedMemBytes, 0);
        ASSERT_EQ(peakTrackedMemBytes, 0);
        tracker.add(-100);
    };

    assertStandalone(OperationMemoryUsageTracker::createSimpleMemoryUsageTrackerForStage(*expCtx));
    assertStandalone(OperationMemoryUsageTracker::createMemoryUsageTrackerForStage(*expCtx));
}

/**
 * The attach-time publish must consume the "never reported" state. A tracker that never crossed a
 * chunk boundary before being stashed publishes its exact totals on reattach, and a later release
 * to zero must still report through the return-to-zero rule -- otherwise CurOp keeps a stale
 * non-zero value for the resumed operation.
 */
TEST_F(OperationMemoryUsageTrackerTest, AttachPublishConsumesNeverReportedState) {
    unittest::ServerParameterGuard featureFlagController("featureFlagQueryMemoryTracking", true);
    // A large chunk size keeps every update in this test below the first boundary, so nothing is
    // reported through addInternal() and the tracker stays in the "never reported" state.
    unittest::ServerParameterGuard chunkSizeGuard("internalQueryMaxWriteToCurOpMemoryUsageBytes",
                                                  10 * 1024 * 1024);

    auto expCtx = getExpCtx();
    OperationContext* opCtx = expCtx->getOperationContext();

    auto stageTracker =
        OperationMemoryUsageTracker::createSimpleMemoryUsageTrackerForStage(*expCtx);
    stageTracker.add(100);

    // Sub-chunk usage never reaches CurOp on its own.
    ASSERT_EQ(getCurOpMemoryStats().first, 0);

    // Stash the tracker (as a cursor does between getMores) and reattach it: the attach publishes
    // the exact totals to CurOp even though no boundary was ever crossed.
    auto opTracker = OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(opCtx);
    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(opCtx, std::move(opTracker));
    auto [inUseTrackedMemBytes, peakTrackedMemBytes] = getCurOpMemoryStats();
    ASSERT_EQ(inUseTrackedMemBytes, 100);
    ASSERT_GT(peakTrackedMemBytes, 0);

    // An increase that stays within the same chunk must not report: consuming the "never reported"
    // state does not turn chunking off.
    stageTracker.add(150);
    std::tie(inUseTrackedMemBytes, peakTrackedMemBytes) = getCurOpMemoryStats();
    ASSERT_EQ(inUseTrackedMemBytes, 100);

    // Releasing all memory must drive CurOp back to zero rather than leave it stale at 100: the
    // publish above consumed the "never reported" state. The peak reflects the high-water mark.
    stageTracker.add(-250);
    std::tie(inUseTrackedMemBytes, peakTrackedMemBytes) = getCurOpMemoryStats();
    ASSERT_EQ(inUseTrackedMemBytes, 0);
    ASSERT_EQ(peakTrackedMemBytes, 250);
}

/**
 * A knob-backed limit built via loadMemoryLimit() must resolve its value from the query knob (its
 * backing server parameter) against the operation, not from any snapshot taken at construction.
 */
TEST_F(OperationMemoryUsageTrackerTest, KnobBackedLimitResolvesFromKnob) {
    OperationContext* opCtx = getExpCtx()->getOperationContext();
    QueryKnobGuardForTest knobGuard{opCtx, "internalDocumentSourceGroupMaxMemoryBytes", 100LL};

    SimpleMemoryUsageTracker tracker{
        loadMemoryLimit(StageMemoryLimit::DocumentSourceGroupMaxMemoryBytes)};
    ASSERT_EQ(tracker.maxAllowedMemoryUsageBytes(opCtx), 100);
}

/**
 * withinMemoryLimit()/assertWithinMemoryLimit() on a knob-backed tracker must enforce the knob's
 * value, not a hard-coded default.
 */
TEST_F(OperationMemoryUsageTrackerTest, WithinMemoryLimitEnforcesKnobBackedLimit) {
    OperationContext* opCtx = getExpCtx()->getOperationContext();
    QueryKnobGuardForTest knobGuard{opCtx, "internalDocumentSourceGroupMaxMemoryBytes", 100LL};

    SimpleMemoryUsageTracker tracker{
        loadMemoryLimit(StageMemoryLimit::DocumentSourceGroupMaxMemoryBytes)};

    tracker.add(50);
    ASSERT_TRUE(tracker.withinMemoryLimit(opCtx));

    tracker.add(51);
    ASSERT_FALSE(tracker.withinMemoryLimit(opCtx));
}

/**
 * The value is genuinely read from the knob: a different guarded value yields a different limit.
 */
TEST_F(OperationMemoryUsageTrackerTest, KnobBackedLimitTracksGuardedValue) {
    OperationContext* opCtx = getExpCtx()->getOperationContext();
    QueryKnobGuardForTest knobGuard{opCtx, "internalDocumentSourceGroupMaxMemoryBytes", 4242LL};

    SimpleMemoryUsageTracker tracker{
        loadMemoryLimit(StageMemoryLimit::DocumentSourceGroupMaxMemoryBytes)};
    ASSERT_EQ(tracker.maxAllowedMemoryUsageBytes(opCtx), 4242);
}

/**
 * With a null OperationContext a knob-backed limit returns the knob's global value without
 * latching it: a later read that does have an operation resolves against that operation's
 * QueryKnobConfiguration.
 */
TEST_F(OperationMemoryUsageTrackerTest, NullOpCtxReadsGlobalValueWithoutLatching) {
    OperationContext* opCtx = getExpCtx()->getOperationContext();
    MemoryUsageLimit limit = loadMemoryLimit(StageMemoryLimit::DocumentSourceGroupMaxMemoryBytes);
    {
        QueryKnobGuardForTest knobGuard{opCtx, "internalDocumentSourceGroupMaxMemoryBytes", 100LL};
        ASSERT_EQ(limit.get(nullptr), 100);
    }
    QueryKnobGuardForTest knobGuard{opCtx, "internalDocumentSourceGroupMaxMemoryBytes", 4242LL};
    ASSERT_EQ(limit.get(opCtx), 4242);
}

/**
 * The first get() with an operation latches the resolved value: a second get() under a different
 * configuration still returns the first-resolved value.
 */
TEST_F(OperationMemoryUsageTrackerTest, KnobBackedLimitLatchesFirstResolvedValue) {
    OperationContext* opCtx = getExpCtx()->getOperationContext();
    MemoryUsageLimit limit = loadMemoryLimit(StageMemoryLimit::DocumentSourceGroupMaxMemoryBytes);
    {
        QueryKnobGuardForTest knobGuard{opCtx, "internalDocumentSourceGroupMaxMemoryBytes", 100LL};
        ASSERT_EQ(limit.get(opCtx), 100);
    }
    QueryKnobGuardForTest knobGuard{opCtx, "internalDocumentSourceGroupMaxMemoryBytes", 4242LL};
    ASSERT_EQ(limit.get(opCtx), 100);
}

/**
 * A stage reports two figures: everything it holds, and the part of it not already charged at its
 * allocation. The stage compares the full figure against its own limit, because that is what a
 * spilling decision must see. The operation tracker, at the top of the chain, takes the unique
 * figure, so that each byte is counted once in the operation's total.
 */
TEST_F(OperationMemoryUsageTrackerTest, StageLimitUsesFullAndOperationTotalUsesUnique) {
    unittest::ServerParameterGuard featureFlagController("featureFlagQueryMemoryTracking", true);
    auto expCtx = getExpCtx();
    OperationContext* opCtx = expCtx->getOperationContext();

    auto stage = OperationMemoryUsageTracker::createSimpleMemoryUsageTrackerForStage(*expCtx);
    auto* opTracker = OperationMemoryUsageTracker::getIfExists(opCtx);
    ASSERT_TRUE(opTracker);

    // 100 bytes held, 40 of which are not already charged elsewhere.
    stage.add(100, 40);

    // The stage holds all 100 and its limit check sees them.
    ASSERT_EQ(stage.inUseTrackedMemoryBytes(), 100);
    ASSERT_EQ(stage.inUseUniqueMemoryBytes(), 40);

    // The operation total counts each byte once: the unique 40, not the 100 the stage holds.
    ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 40);
    ASSERT_EQ(opTracker->peakTrackedMemoryBytes(), 40);

    // A stage limit of 60 is exceeded by the full figure, though the unique figure is under it.
    SimpleMemoryUsageTracker limited{opTracker, MemoryUsageLimit{60}};
    limited.add(100, 40);
    ASSERT_FALSE(limited.withinMemoryLimit(opCtx));
    limited.add(-100, -40);
    ASSERT_TRUE(limited.withinMemoryLimit(opCtx));

    stage.add(-100, -40);
    ASSERT_EQ(stage.inUseTrackedMemoryBytes(), 0);
    ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 0);
}

/**
 * The per-operation limit is compared against the unique figure. A stage can hold more than the
 * operation limit in total without failing the query, so long as most of it was charged at its
 * allocation, and fails once the bytes not charged that way cross the limit.
 */
TEST_F(OperationMemoryUsageTrackerTest, OperationLimitUsesUniqueFigure) {
    unittest::ServerParameterGuard featureFlagController("featureFlagQueryMemoryTracking", true);
    unittest::ServerParameterGuard perOpLimit("internalQueryMaxMemoryUsageBytesPerOperation", 50);
    auto expCtx = getExpCtx();
    OperationContext* opCtx = expCtx->getOperationContext();

    auto stage = OperationMemoryUsageTracker::createSimpleMemoryUsageTrackerForStage(*expCtx);
    auto* opTracker = OperationMemoryUsageTracker::getIfExists(opCtx);
    ASSERT_TRUE(opTracker);

    // 100 held against a limit of 50, but only 40 count toward the operation.
    stage.add(100, 40);
    ASSERT_TRUE(opTracker->withinMemoryLimit(opCtx));
    ASSERT_TRUE(stage.withinMemoryLimit(opCtx));

    // Another 20 unique bytes take the operation over its limit of 50.
    stage.add(20, 20);
    ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 60);
    ASSERT_FALSE(opTracker->withinMemoryLimit(opCtx));
    // The stage's own check walks the chain, so it fails on the operation's limit too.
    ASSERT_FALSE(stage.withinMemoryLimit(opCtx));

    stage.add(-120, -60);
    ASSERT_TRUE(opTracker->withinMemoryLimit(opCtx));
}

/**
 * CurOp reports the operation tracker's figure, which is the unique one: the in-use value, the
 * peak, and the return to zero when the stage releases what it reported.
 */
TEST_F(OperationMemoryUsageTrackerTest, CurOpReportsUniqueFigureAndReturnsToZero) {
    unittest::ServerParameterGuard featureFlagController("featureFlagQueryMemoryTracking", true);
    unittest::ServerParameterGuard chunkSizeGuard("internalQueryMaxWriteToCurOpMemoryUsageBytes",
                                                  1);
    auto expCtx = getExpCtx();

    auto stage = OperationMemoryUsageTracker::createSimpleMemoryUsageTrackerForStage(*expCtx);

    stage.add(100, 40);
    auto [inUse, peak] = getCurOpMemoryStats();
    ASSERT_EQ(inUse, 40);
    ASSERT_EQ(peak, 40);

    // A larger unique charge raises both; a larger full charge on its own does not.
    stage.add(500, 0);
    std::tie(inUse, peak) = getCurOpMemoryStats();
    ASSERT_EQ(inUse, 40);
    ASSERT_EQ(peak, 40);

    stage.add(0, 30);
    std::tie(inUse, peak) = getCurOpMemoryStats();
    ASSERT_EQ(inUse, 70);
    ASSERT_EQ(peak, 70);

    // Releasing both figures brings the in-use value back to zero and keeps the peak.
    stage.add(-600, -70);
    std::tie(inUse, peak) = getCurOpMemoryStats();
    ASSERT_EQ(inUse, 0);
    ASSERT_EQ(peak, 70);
}

/**
 * A stage that is rebound to another operation moves both of its figures: the old operation gives
 * back the unique bytes and the new one takes them, while the stage keeps its own full figure.
 */
TEST_F(OperationMemoryUsageTrackerTest, RebindMovesBothFigures) {
    unittest::ServerParameterGuard featureFlagController("featureFlagQueryMemoryTracking", true);
    auto expCtx = getExpCtx();
    OperationContext* opCtx = expCtx->getOperationContext();

    auto stage = OperationMemoryUsageTracker::createSimpleMemoryUsageTrackerForStage(*expCtx);
    stage.add(100, 40);
    auto* opTracker = OperationMemoryUsageTracker::getIfExists(opCtx);
    ASSERT_TRUE(opTracker);
    ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 40);

    // Rebinding to the same operation nets to zero rather than double counting either figure.
    OperationMemoryUsageTracker::rebindToOperation(stage, *expCtx, opCtx);
    ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 40);
    ASSERT_EQ(stage.inUseTrackedMemoryBytes(), 100);
    ASSERT_EQ(stage.inUseUniqueMemoryBytes(), 40);

    // Detaching from the base gives the unique bytes back, and the stage keeps both of its own.
    stage.resetBase(nullptr);
    ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 0);
    ASSERT_EQ(stage.inUseTrackedMemoryBytes(), 100);
    ASSERT_EQ(stage.inUseUniqueMemoryBytes(), 40);

    // Reattaching puts the same unique bytes back on the operation.
    stage.resetBase(opTracker);
    ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 40);

    stage.add(-100, -40);
    ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 0);
}

/**
 * Charging and releasing bytes moves the figure the limit is checked against and its peak. On the
 * operation tracker that is the unique figure, so the two readers agree. The full figure is not
 * readable.
 */
TEST_F(OperationMemoryUsageTrackerTest, ChargeAndReleaseBytesMoveTheTrackedFigure) {
    unittest::ServerParameterGuard featureFlagController("featureFlagQueryMemoryTracking", true);
    auto expCtx = getExpCtx();
    OperationContext* opCtx = expCtx->getOperationContext();
    auto* opTracker = OperationMemoryUsageTracker::getOperationMemoryUsageTracker(opCtx);

    MemoryCharging* charging = opTracker;
    charging->chargeBytes(100);
    ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 100);
    ASSERT_EQ(opTracker->inUseUniqueMemoryBytes(), 100);
    ASSERT_EQ(opTracker->peakTrackedMemoryBytes(), 100);

    charging->releaseBytes(40);
    ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 60);
    ASSERT_EQ(opTracker->inUseUniqueMemoryBytes(), 60);
    ASSERT_EQ(opTracker->peakTrackedMemoryBytes(), 100);

    charging->releaseBytes(60);
    ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 0);
    ASSERT_EQ(opTracker->inUseUniqueMemoryBytes(), 0);
}

TEST_F(OperationMemoryUsageTrackerTest, ChargeBytesEnforcesTheOperationLimit) {
    unittest::ServerParameterGuard featureFlagController("featureFlagQueryMemoryTracking", true);
    unittest::ServerParameterGuard perOpLimit("internalQueryMaxMemoryUsageBytesPerOperation", 50);
    auto expCtx = getExpCtx();
    OperationContext* opCtx = expCtx->getOperationContext();
    auto* opTracker = OperationMemoryUsageTracker::getOperationMemoryUsageTracker(opCtx);

    opTracker->chargeBytes(50);
    ASSERT_THROWS_CODE(
        opTracker->chargeBytes(1), AssertionException, ErrorCodes::ExceededMemoryLimit);

    // The failing charge stays counted, so the error reports what the operation needed.
    ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 51);
}

TEST_F(OperationMemoryUsageTrackerTest, AmbientGuardChargesTheOperationTracker) {
    unittest::ServerParameterGuard featureFlagController("featureFlagQueryMemoryTracking", true);
    auto expCtx = getExpCtx();
    OperationContext* opCtx = expCtx->getOperationContext();
    auto* opTracker = OperationMemoryUsageTracker::getOperationMemoryUsageTracker(opCtx);

    {
        AmbientMemoryChargingGuard guard(opTracker);
        chargeAmbient(32);
        ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 32);

        {
            AmbientMemoryChargingGuard suspended(nullptr);
            chargeAmbient(1000);
            ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 32);
        }

        releaseAmbient(32);
        ASSERT_EQ(opTracker->inUseTrackedMemoryBytes(), 0);
    }
}

/**
 * Tests for the memory accounting shared by the threads of one operation. Worker threads are
 * simulated by further OperationContexts, each on its own Client.
 */
class SharedBudgetTest : public OperationMemoryUsageTrackerTest {
protected:
    struct Worker {
        ServiceContext::UniqueClient client;
        ServiceContext::UniqueOperationContext opCtx;
        std::unique_ptr<SharedBudgetScope> scope;
    };

    OperationContext* mainOpCtx() {
        return getExpCtx()->getOperationContext();
    }

    Worker makeWorker() {
        Worker worker;
        worker.client = getServiceContext()->getService()->makeClient("worker");
        worker.opCtx = worker.client->makeOperationContext();
        worker.scope = SharedBudgetScope::create(mainOpCtx(), worker.opCtx.get());
        return worker;
    }

    // Releases the worker's connection, then its OperationContext, as the worker pool does.
    void finish(Worker& worker) {
        worker.scope.reset();
        worker.opCtx.reset();
        worker.client.reset();
    }

    unittest::ServerParameterGuard featureFlag{"featureFlagQueryMemoryTracking", true};
};

/**
 * A change reaches the budget only once it amounts to a chunk, or when the figure returns to zero.
 */
TEST_F(SharedBudgetTest, TrackerSyncsInChunksInBothDirections) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 100};
    auto tracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto budget = tracker->getOrCreateSharedBudget(mainOpCtx());
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);

    tracker->add(60);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);
    tracker->add(60);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 120);
    tracker->add(180);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 300);

    // A release of a chunk is forwarded like a charge; a smaller one is not.
    tracker->add(-150);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 150);
    tracker->add(-50);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 150);

    // Returning to zero is always forwarded.
    tracker->add(-100);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);
}

/**
 * A worker enforces the operation's limit, not one resolved from its own OperationContext.
 */
TEST_F(SharedBudgetTest, WorkerAdoptsTheOperationsLimit) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());

    // The operation's limit is higher than the global one the worker would see.
    {
        QueryKnobGuardForTest override{
            mainOpCtx(), "internalQueryMaxMemoryUsageBytesPerOperation", 2000};
        auto budget = mainTracker->getOrCreateSharedBudget(mainOpCtx());
        ASSERT_EQ(budget->maxAllowedMemoryUsageBytes(), 2000);
    }
    QueryKnobGuardForTest global{mainOpCtx(), "internalQueryMaxMemoryUsageBytesPerOperation", 1000};

    auto worker = makeWorker();
    auto* workerTracker = OperationMemoryUsageTracker::getIfExists(worker.opCtx.get());
    ASSERT_EQ(workerTracker->maxAllowedMemoryUsageBytes(worker.opCtx.get()), 2000);

    // Over the global limit but within the operation's: fine.
    workerTracker->add(1500);
    ASSERT_TRUE(workerTracker->withinMemoryLimit(worker.opCtx.get()));
    ASSERT_TRUE(mainTracker->withinMemoryLimit(mainOpCtx()));

    workerTracker->add(-1500);
    finish(worker);
}

/**
 * What a tracker holds when connected is sent at once, whether or not it amounts to a chunk.
 */
TEST_F(SharedBudgetTest, ConnectingSendsTheFigureAlreadyHeld) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 100};
    auto tracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    tracker->add(500);

    auto budget = tracker->getOrCreateSharedBudget(mainOpCtx());
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 500);

    tracker->add(-500);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);
}

/**
 * Creating the budget sends the main thread's whole figure, even one smaller than a chunk. Changes
 * after that wait for a chunk again.
 */
TEST_F(SharedBudgetTest, CreatingTheBudgetSendsAFigureSmallerThanAChunk) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 100};
    auto tracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    tracker->add(60);

    auto budget = tracker->getOrCreateSharedBudget(mainOpCtx());
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 60);

    // 60 more is below a chunk since the last sync, so it stays local.
    tracker->add(60);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 60);

    // A return to zero is always sent.
    tracker->add(-120);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);
}

/**
 * The peak the main thread reached before sharing goes to the budget at creation, even though its
 * figure has dropped since and there is nothing to send.
 */
TEST_F(SharedBudgetTest, CreatingTheBudgetSendsTheMainThreadsPeak) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 100};
    auto tracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    tracker->add(1000);
    tracker->add(-1000);
    ASSERT_EQ(tracker->peakTrackedMemoryBytes(), 1000);

    auto budget = tracker->getOrCreateSharedBudget(mainOpCtx());
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);
    ASSERT_EQ(budget->peakTrackedMemoryBytes(), 1000);
}

/**
 * A new getMore's CurOp, attached while workers are still leased, shows the peak from before the
 * sharing began.
 */
TEST_F(SharedBudgetTest, ReattachedCurOpShowsThePeakFromBeforeSharing) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 100};
    QueryKnobGuardForTest curOpChunk{
        mainOpCtx(), "internalQueryMaxWriteToCurOpMemoryUsageBytes", 100};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    mainTracker->add(1000);
    mainTracker->add(-800);

    auto worker = makeWorker();
    auto budget = mainTracker->getOrCreateSharedBudget(mainOpCtx());
    ASSERT_EQ(budget->peakTrackedMemoryBytes(), 1000);

    auto stashed = OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(mainOpCtx());

    // The next getMore has a CurOp with no history.
    auto client = getServiceContext()->getService()->makeClient("getMore");
    auto nextOpCtx = client->makeOperationContext();
    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(nextOpCtx.get(), std::move(stashed));
    ASSERT_EQ(CurOp::get(nextOpCtx.get())->getInUseTrackedMemoryBytes(), 200);
    ASSERT_EQ(CurOp::get(nextOpCtx.get())->getPeakTrackedMemoryBytes(), 1000);

    finish(worker);
    mainTracker->add(-200);
}

/**
 * The limit follows the memory in use across the threads, not the main tracker's own balance, which
 * is signed and can be well above the live total once a worker has released what the main thread
 * charged.
 */
TEST_F(SharedBudgetTest, ConnectedTrackerIsCheckedAgainstTheBudgetNotItsOwnBalance) {
    QueryKnobGuardForTest limit{mainOpCtx(), "internalQueryMaxMemoryUsageBytesPerOperation", 1000};
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto worker = makeWorker();
    auto* workerTracker = OperationMemoryUsageTracker::getIfExists(worker.opCtx.get());
    auto budget = mainTracker->getOrCreateSharedBudget(mainOpCtx());

    mainTracker->add(600);
    workerTracker->add(-600);
    mainTracker->add(600);

    // 600 bytes are live, though the main balance is 1200.
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 600);
    ASSERT_TRUE(mainTracker->withinMemoryLimit(mainOpCtx()));
    ASSERT_EQ(mainTracker->remainingMemoryUsageBytes(mainOpCtx()), 400);

    mainTracker->add(-1200);
    workerTracker->add(600);
    finish(worker);
}

/**
 * The main tracker's own peak does not follow its signed balance while connected, so what it takes
 * over on disconnect, and what CurOp shows, is the peak of the real total.
 */
TEST_F(SharedBudgetTest, ConnectedTrackerDoesNotInflateItsPeakFromItsOwnBalance) {
    QueryKnobGuardForTest limit{mainOpCtx(), "internalQueryMaxMemoryUsageBytesPerOperation", 1000};
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto worker = makeWorker();
    auto* workerTracker = OperationMemoryUsageTracker::getIfExists(worker.opCtx.get());
    auto budget = mainTracker->getOrCreateSharedBudget(mainOpCtx());

    mainTracker->add(600);
    workerTracker->add(-600);
    mainTracker->add(600);

    // The balance is 1200, the real peak 600, and the local peak was left alone.
    ASSERT_EQ(budget->peakTrackedMemoryBytes(), 600);
    ASSERT_EQ(mainTracker->peakTrackedMemoryBytes(), 0);

    // The last lease ends: the main tracker takes over the budget's peak.
    finish(worker);
    ASSERT_EQ(mainTracker->peakTrackedMemoryBytes(), 600);
    ASSERT_EQ(CurOp::get(mainOpCtx())->getPeakTrackedMemoryBytes(), 600);

    mainTracker->add(-600);
}

/**
 * The budget is created once per operation, from its limit, and found again by the next caller.
 */
TEST_F(SharedBudgetTest, BudgetIsCreatedOncePerOperationFromItsLimit) {
    QueryKnobGuardForTest limit{mainOpCtx(), "internalQueryMaxMemoryUsageBytesPerOperation", 4242};
    auto tracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());

    auto budget = tracker->getOrCreateSharedBudget(mainOpCtx());
    ASSERT_EQ(budget->maxAllowedMemoryUsageBytes(), 4242);
    ASSERT_EQ(tracker->getOrCreateSharedBudget(mainOpCtx()), budget);
}

TEST_F(SharedBudgetTest, ThreadsOfAnOperationAreCountedTogether) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    mainTracker->add(30);

    auto first = makeWorker();
    auto second = makeWorker();
    auto budget = mainTracker->getOrCreateSharedBudget(mainOpCtx());
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 30);

    auto* firstTracker = OperationMemoryUsageTracker::getIfExists(first.opCtx.get());
    auto* secondTracker = OperationMemoryUsageTracker::getIfExists(second.opCtx.get());
    ASSERT_TRUE(firstTracker);
    ASSERT_TRUE(secondTracker);
    ASSERT_NE(firstTracker, secondTracker);
    ASSERT_NE(firstTracker, mainTracker.get());

    firstTracker->add(100);
    secondTracker->add(200);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 330);
    ASSERT_EQ(budget->peakTrackedMemoryBytes(), 330);

    // The workers' figures stay their own; only the shared total is the operation's.
    ASSERT_EQ(firstTracker->inUseTrackedMemoryBytes(), 100);
    ASSERT_EQ(secondTracker->inUseTrackedMemoryBytes(), 200);
    ASSERT_EQ(mainTracker->inUseTrackedMemoryBytes(), 30);

    firstTracker->add(-100);
    secondTracker->add(-200);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 30);
    ASSERT_EQ(budget->peakTrackedMemoryBytes(), 330);

    finish(first);
    finish(second);
    mainTracker->add(-30);
}

/**
 * Charging never fails. While the total is over the limit, every thread's check fails, not only
 * that of the thread that crossed it.
 */
TEST_F(SharedBudgetTest, ExceedingTheLimitFailsEveryThread) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    QueryKnobGuardForTest limit{mainOpCtx(), "internalQueryMaxMemoryUsageBytesPerOperation", 1000};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto worker = makeWorker();
    auto* workerTracker = OperationMemoryUsageTracker::getIfExists(worker.opCtx.get());

    // Neither thread is over the limit, nor the total.
    mainTracker->add(600);
    ASSERT_TRUE(mainTracker->withinMemoryLimit(mainOpCtx()));
    ASSERT_TRUE(workerTracker->withinMemoryLimit(worker.opCtx.get()));

    workerTracker->add(600);
    ASSERT_FALSE(workerTracker->withinMemoryLimit(worker.opCtx.get()));
    // The main thread did not cross it, but is not within it either.
    ASSERT_FALSE(mainTracker->withinMemoryLimit(mainOpCtx()));

    // The error reports the use across threads.
    ASSERT_THROWS_WITH_CHECK(mainTracker->assertWithinMemoryLimit(mainOpCtx(), "test"),
                             DBException,
                             [](const DBException& ex) {
                                 ASSERT_EQ(ex.code(), ErrorCodes::ExceededMemoryLimit);
                                 ASSERT_STRING_CONTAINS(ex.reason(), "across all threads");
                             });

    // With the memory given back, every thread is within the limit.
    workerTracker->add(-600);
    ASSERT_TRUE(mainTracker->withinMemoryLimit(mainOpCtx()));
    ASSERT_TRUE(workerTracker->withinMemoryLimit(worker.opCtx.get()));
    mainTracker->add(-600);
    ASSERT_EQ(mainTracker->getOrCreateSharedBudget(mainOpCtx())->inUseUniqueMemoryBytes(), 0);

    finish(worker);
}

/**
 * A stage that spills takes the total back under the limit, and the operation carries on.
 */
TEST_F(SharedBudgetTest, OverTheLimitAndBackUnderBySpillingIsNotAFailure) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    QueryKnobGuardForTest limit{mainOpCtx(), "internalQueryMaxMemoryUsageBytesPerOperation", 1000};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto worker = makeWorker();
    auto* workerTracker = OperationMemoryUsageTracker::getIfExists(worker.opCtx.get());

    mainTracker->add(600);
    workerTracker->add(600);
    ASSERT_FALSE(workerTracker->withinMemoryLimit(worker.opCtx.get()));
    ASSERT_FALSE(mainTracker->withinMemoryLimit(mainOpCtx()));

    // The stage spills instead of failing.
    workerTracker->assertCanSpill(/*canSpill=*/true, "test", /*inRouter=*/false);
    workerTracker->add(-600);

    ASSERT_TRUE(workerTracker->withinMemoryLimit(worker.opCtx.get()));
    ASSERT_TRUE(mainTracker->withinMemoryLimit(mainOpCtx()));
    mainTracker->assertWithinMemoryLimit(mainOpCtx(), "test");

    mainTracker->add(-600);
    finish(worker);
}

/**
 * Every thread's changes are reported to the main operation's CurOp, and only to it.
 */
TEST_F(SharedBudgetTest, MainCurOpFollowsWorkersWhileTheMainTrackerIsIdle) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    QueryKnobGuardForTest curOpChunk{
        mainOpCtx(), "internalQueryMaxWriteToCurOpMemoryUsageBytes", 1};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto first = makeWorker();
    auto second = makeWorker();
    auto* firstTracker = OperationMemoryUsageTracker::getIfExists(first.opCtx.get());
    auto* secondTracker = OperationMemoryUsageTracker::getIfExists(second.opCtx.get());

    // Memory held only by workers shows up.
    firstTracker->add(70);
    auto [inUse, peak] = getCurOpMemoryStats();
    ASSERT_EQ(inUse, 70);
    ASSERT_EQ(peak, 70);

    secondTracker->add(40);
    std::tie(inUse, peak) = getCurOpMemoryStats();
    ASSERT_EQ(inUse, 110);
    ASSERT_EQ(peak, 110);

    // A release is shown at once. The peak stays.
    firstTracker->add(-70);
    std::tie(inUse, peak) = getCurOpMemoryStats();
    ASSERT_EQ(inUse, 40);
    ASSERT_EQ(peak, 110);

    // The main thread's own memory is counted with theirs.
    mainTracker->add(30);
    std::tie(inUse, peak) = getCurOpMemoryStats();
    ASSERT_EQ(inUse, 70);

    secondTracker->add(-40);
    std::tie(inUse, peak) = getCurOpMemoryStats();
    ASSERT_EQ(inUse, 30);
    ASSERT_EQ(peak, 110);

    // The workers' own CurOps are not reported on.
    ASSERT_EQ(CurOp::get(first.opCtx.get())->getInUseTrackedMemoryBytes(), 0);
    ASSERT_EQ(CurOp::get(first.opCtx.get())->getPeakTrackedMemoryBytes(), 0);

    finish(first);
    finish(second);

    // Back on one thread: the main figure and the workers' peak.
    std::tie(inUse, peak) = getCurOpMemoryStats();
    ASSERT_EQ(inUse, 30);
    ASSERT_EQ(peak, 110);

    mainTracker->add(-30);
}

/**
 * The budget lives until the last scope is released, when the main tracker goes back to enforcing
 * its own limit.
 */
TEST_F(SharedBudgetTest, LastScopeToEndDisconnectsTheMainTracker) {
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto first = makeWorker();
    auto second = makeWorker();
    auto budget = mainTracker->getOrCreateSharedBudget(mainOpCtx());

    finish(first);
    ASSERT_EQ(mainTracker->getOrCreateSharedBudget(mainOpCtx()), budget);

    finish(second);
    // A new budget, so the previous one was released.
    auto next = mainTracker->getOrCreateSharedBudget(mainOpCtx());
    ASSERT_NE(next, budget);
    ASSERT_EQ(next->inUseUniqueMemoryBytes(), 0);
}

/**
 * A tracker that reconnects starts from zero in the new budget: what it held is sent again.
 */
TEST_F(SharedBudgetTest, ReconnectingSendsTheWholeFigureToTheNewBudget) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    mainTracker->add(500);

    auto first = makeWorker();
    auto budget = mainTracker->getOrCreateSharedBudget(mainOpCtx());
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 500);
    finish(first);

    auto second = makeWorker();
    auto next = mainTracker->getOrCreateSharedBudget(mainOpCtx());
    ASSERT_NE(next, budget);
    ASSERT_EQ(next->inUseUniqueMemoryBytes(), 500);

    finish(second);
    mainTracker->add(-500);
}

/**
 * With memory tracking off, no tracker is created for a worker.
 */
TEST_F(SharedBudgetTest, NothingIsConnectedWhenMemoryTrackingIsDisabled) {
    unittest::ServerParameterGuard disabled{"featureFlagQueryMemoryTracking", false};
    auto client = getServiceContext()->getService()->makeClient("worker");
    auto workerOpCtx = client->makeOperationContext();

    ASSERT_FALSE(SharedBudgetScope::create(mainOpCtx(), workerOpCtx.get()));
    ASSERT_FALSE(OperationMemoryUsageTracker::hasTrackerOnOpCtx(mainOpCtx()));
    ASSERT_FALSE(OperationMemoryUsageTracker::hasTrackerOnOpCtx(workerOpCtx.get()));
}

/**
 * The main tracker is stashed still connected to the budget; reporting moves to the next opCtx's
 * CurOp.
 */
TEST_F(SharedBudgetTest, TrackerStillConnectedCanBeStashedAndReattached) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    QueryKnobGuardForTest curOpChunk{
        mainOpCtx(), "internalQueryMaxWriteToCurOpMemoryUsageBytes", 1};
    auto worker = makeWorker();
    auto mainTracker = OperationMemoryUsageTracker::getOwningIfExists(mainOpCtx());
    ASSERT_TRUE(mainTracker);
    auto budget = mainTracker->getOrCreateSharedBudget(mainOpCtx());
    auto* workerTracker = OperationMemoryUsageTracker::getIfExists(worker.opCtx.get());
    workerTracker->add(70);

    auto stashed = OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(mainOpCtx());
    ASSERT_EQ(stashed, mainTracker);
    ASSERT_FALSE(OperationMemoryUsageTracker::hasTrackerOnOpCtx(mainOpCtx()));

    // While stashed, nothing is reported.
    workerTracker->add(30);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 100);

    // The next getMore.
    auto client = getServiceContext()->getService()->makeClient("getMore");
    auto nextOpCtx = client->makeOperationContext();
    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(nextOpCtx.get(), std::move(stashed));
    ASSERT_EQ(CurOp::get(nextOpCtx.get())->getInUseTrackedMemoryBytes(), 100);

    workerTracker->add(-100);
    ASSERT_EQ(CurOp::get(nextOpCtx.get())->getInUseTrackedMemoryBytes(), 0);
    ASSERT_EQ(CurOp::get(nextOpCtx.get())->getPeakTrackedMemoryBytes(), 100);

    finish(worker);
}

/**
 * Attaching a tracker with reporting off stops the budget from reporting, even when the tracker was
 * not detached first.
 */
TEST_F(SharedBudgetTest, AttachingWithoutReportingStopsTheBudgetReporting) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    QueryKnobGuardForTest curOpChunk{
        mainOpCtx(), "internalQueryMaxWriteToCurOpMemoryUsageBytes", 1};
    auto worker = makeWorker();
    auto mainTracker = OperationMemoryUsageTracker::getOwningIfExists(mainOpCtx());
    ASSERT_TRUE(mainTracker);
    auto* workerTracker = OperationMemoryUsageTracker::getIfExists(worker.opCtx.get());
    auto* mainCurOp = CurOp::get(mainOpCtx());

    workerTracker->add(100);
    ASSERT_EQ(mainCurOp->getInUseTrackedMemoryBytes(), 100);

    auto client = getServiceContext()->getService()->makeClient("consumer");
    auto otherOpCtx = client->makeOperationContext();
    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(
        otherOpCtx.get(), mainTracker, OperationMemoryUsageTracker::ReportToCurOp::kNo);

    // Neither CurOp follows the workers now.
    workerTracker->add(50);
    ASSERT_EQ(mainCurOp->getInUseTrackedMemoryBytes(), 100);
    ASSERT_EQ(CurOp::get(otherOpCtx.get())->getInUseTrackedMemoryBytes(), 0);

    workerTracker->add(-150);
    finish(worker);
}

/**
 * A budget created for a tracker that does not report to CurOp does not report either. Attaching
 * the tracker with reporting on starts it.
 */
TEST_F(SharedBudgetTest, CreatingTheBudgetWithoutReportingDoesNotReport) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    QueryKnobGuardForTest curOpChunk{
        mainOpCtx(), "internalQueryMaxWriteToCurOpMemoryUsageBytes", 1};
    auto tracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(
        mainOpCtx(), tracker, OperationMemoryUsageTracker::ReportToCurOp::kNo);
    auto* curOp = CurOp::get(mainOpCtx());

    tracker->add(100);
    ASSERT_EQ(curOp->getInUseTrackedMemoryBytes(), 0);

    // The budget takes over the 100 bytes already held, and neither that nor later changes reach
    // the CurOp.
    auto budget = tracker->getOrCreateSharedBudget(mainOpCtx());
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 100);
    ASSERT_EQ(curOp->getInUseTrackedMemoryBytes(), 0);
    ASSERT_EQ(curOp->getPeakTrackedMemoryBytes(), 0);

    tracker->add(50);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 150);
    ASSERT_EQ(curOp->getInUseTrackedMemoryBytes(), 0);
    ASSERT_EQ(curOp->getPeakTrackedMemoryBytes(), 0);

    // Attaching with reporting on makes the budget report what it holds.
    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(
        mainOpCtx(), tracker, OperationMemoryUsageTracker::ReportToCurOp::kYes);
    ASSERT_EQ(curOp->getInUseTrackedMemoryBytes(), 150);
    ASSERT_EQ(curOp->getPeakTrackedMemoryBytes(), 150);

    tracker->add(-150);
}

/**
 * The peak a tracker reached before the budget was created, while not reporting to CurOp, is kept
 * by the budget even though the figure has dropped since. It reaches the CurOp once reporting is
 * on.
 */
TEST_F(SharedBudgetTest, CreatingTheBudgetWithoutReportingKeepsThePeak) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 100};
    QueryKnobGuardForTest curOpChunk{
        mainOpCtx(), "internalQueryMaxWriteToCurOpMemoryUsageBytes", 1};
    auto tracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(
        mainOpCtx(), tracker, OperationMemoryUsageTracker::ReportToCurOp::kNo);
    auto* curOp = CurOp::get(mainOpCtx());

    tracker->add(1000);
    tracker->add(-1000);
    ASSERT_EQ(tracker->peakTrackedMemoryBytes(), 1000);

    auto budget = tracker->getOrCreateSharedBudget(mainOpCtx());
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);
    ASSERT_EQ(budget->peakTrackedMemoryBytes(), 1000);
    ASSERT_EQ(curOp->getPeakTrackedMemoryBytes(), 0);

    // Changes made after the budget exists reach it but still not the CurOp, and stay below the
    // peak already held.
    tracker->add(300);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 300);
    ASSERT_EQ(budget->peakTrackedMemoryBytes(), 1000);
    ASSERT_EQ(curOp->getInUseTrackedMemoryBytes(), 0);
    ASSERT_EQ(curOp->getPeakTrackedMemoryBytes(), 0);
    tracker->add(-300);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);
    ASSERT_EQ(curOp->getInUseTrackedMemoryBytes(), 0);
    ASSERT_EQ(curOp->getPeakTrackedMemoryBytes(), 0);

    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(
        mainOpCtx(), tracker, OperationMemoryUsageTracker::ReportToCurOp::kYes);
    ASSERT_EQ(curOp->getInUseTrackedMemoryBytes(), 0);
    ASSERT_EQ(curOp->getPeakTrackedMemoryBytes(), 1000);
}

/**
 * Once a worker's scope is released, the worker's tracker no longer feeds the budget: its figures
 * were sent at release, and later changes stay local.
 */
TEST_F(SharedBudgetTest, ReleasedWorkerNoLongerFeedsTheBudget) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto first = makeWorker();
    auto second = makeWorker();
    auto budget = mainTracker->getOrCreateSharedBudget(mainOpCtx());
    auto* firstTracker = OperationMemoryUsageTracker::getIfExists(first.opCtx.get());

    firstTracker->add(100);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 100);

    // The second worker's lease keeps the budget in use.
    first.scope.reset();
    ASSERT_EQ(budget->leases(), 1);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 100);

    firstTracker->add(500);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 100);
    ASSERT_EQ(budget->peakTrackedMemoryBytes(), 100);
    firstTracker->add(-600);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 100);

    finish(first);
    finish(second);

    // Back on one thread: the main tracker holds only what the first worker sent before release.
    ASSERT_EQ(mainTracker->inUseUniqueMemoryBytes(), 100);
    mainTracker->add(-100);
}

/**
 * While stashed, the budget keeps every worker's change and peak. Attaching reports what it holds
 * then.
 */
TEST_F(SharedBudgetTest, ChargesMadeWhileTheMainTrackerIsStashedAreReportedOnAttach) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    QueryKnobGuardForTest curOpChunk{
        mainOpCtx(), "internalQueryMaxWriteToCurOpMemoryUsageBytes", 1};
    auto worker = makeWorker();
    auto mainTracker = OperationMemoryUsageTracker::getOwningIfExists(mainOpCtx());
    auto budget = mainTracker->getOrCreateSharedBudget(mainOpCtx());
    auto* workerTracker = OperationMemoryUsageTracker::getIfExists(worker.opCtx.get());

    workerTracker->add(70);
    ASSERT_EQ(CurOp::get(mainOpCtx())->getInUseTrackedMemoryBytes(), 70);

    auto stashed = OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(mainOpCtx());

    // The worker goes up to 200 and back to 50 while stashed.
    workerTracker->add(130);
    workerTracker->add(-150);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 50);
    ASSERT_EQ(budget->peakTrackedMemoryBytes(), 200);

    // The old CurOp is no longer written to.
    ASSERT_EQ(CurOp::get(mainOpCtx())->getInUseTrackedMemoryBytes(), 70);
    ASSERT_EQ(CurOp::get(mainOpCtx())->getPeakTrackedMemoryBytes(), 70);

    auto client = getServiceContext()->getService()->makeClient("getMore");
    auto nextOpCtx = client->makeOperationContext();
    ASSERT_EQ(CurOp::get(nextOpCtx.get())->getInUseTrackedMemoryBytes(), 0);

    // Attaching reports the current total and the peak.
    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(nextOpCtx.get(), std::move(stashed));
    ASSERT_EQ(CurOp::get(nextOpCtx.get())->getInUseTrackedMemoryBytes(), 50);
    ASSERT_EQ(CurOp::get(nextOpCtx.get())->getPeakTrackedMemoryBytes(), 200);

    // The new CurOp follows the workers.
    workerTracker->add(25);
    ASSERT_EQ(CurOp::get(nextOpCtx.get())->getInUseTrackedMemoryBytes(), 75);
    ASSERT_EQ(CurOp::get(mainOpCtx())->getInUseTrackedMemoryBytes(), 70);

    workerTracker->add(-75);
    finish(worker);
}

/**
 * Memory charged on one thread can be released on another, so a connected tracker can be below zero
 * while the operation's total is not.
 */
TEST_F(SharedBudgetTest, ConnectedTrackerMayGoNegativeWhenAnotherThreadChargedTheMemory) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto worker = makeWorker();
    auto budget = mainTracker->getOrCreateSharedBudget(mainOpCtx());
    auto* workerTracker = OperationMemoryUsageTracker::getIfExists(worker.opCtx.get());

    workerTracker->add(100);
    mainTracker->add(-100);
    ASSERT_EQ(workerTracker->inUseTrackedMemoryBytes(), 100);
    ASSERT_EQ(mainTracker->inUseTrackedMemoryBytes(), -100);
    // The operation holds nothing.
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);
    ASSERT_TRUE(budget->withinMemoryLimit());
    ASSERT_TRUE(mainTracker->withinMemoryLimit(mainOpCtx()));

    // And the other way round.
    mainTracker->add(100);
    workerTracker->add(-100);
    ASSERT_EQ(mainTracker->inUseTrackedMemoryBytes(), 0);
    ASSERT_EQ(workerTracker->inUseTrackedMemoryBytes(), 0);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);
    finish(worker);
}

/**
 * Only a connected tracker may go negative; on one thread a release without a charge is a bug.
 */
TEST_F(SharedBudgetTest, TrackerNotConnectedStillFailsOnUnderflow) {
    auto tracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    ASSERT_TASSERT_CODE(tracker->add(-1), 6128100);
    tracker->add(1);
}

/**
 * Releasing a worker settles the bytes another thread freed, so the operation back on one thread
 * holds exactly what is allocated.
 */
TEST_F(SharedBudgetTest, ReleasingAWorkerSettlesMemoryFreedByAnotherThread) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto worker = makeWorker();
    auto* workerTracker = OperationMemoryUsageTracker::getIfExists(worker.opCtx.get());

    workerTracker->add(100);
    mainTracker->add(-100);
    finish(worker);

    ASSERT_EQ(mainTracker->inUseTrackedMemoryBytes(), 0);
    // No longer connected, so a release without a charge underflows again.
    ASSERT_TASSERT_CODE(mainTracker->add(-1), 6128100);
    mainTracker->add(1);
}

/**
 * A worker below zero, because it released memory another thread charged, settles the same way.
 */
TEST_F(SharedBudgetTest, ReleasingAWorkerBelowZeroSettlesMemoryChargedByAnotherThread) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto worker = makeWorker();
    auto* workerTracker = OperationMemoryUsageTracker::getIfExists(worker.opCtx.get());

    mainTracker->add(100);
    workerTracker->add(-100);
    ASSERT_EQ(workerTracker->inUseTrackedMemoryBytes(), -100);
    finish(worker);

    ASSERT_EQ(mainTracker->inUseTrackedMemoryBytes(), 0);
    ASSERT_EQ(mainTracker->inUseUniqueMemoryBytes(), 0);
}

/**
 * Releasing a worker sends its figures below a chunk, so the main tracker takes over the full
 * total.
 */
TEST_F(SharedBudgetTest, ReleasingAWorkerSendsFiguresBelowAChunk) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1000};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto first = makeWorker();
    auto second = makeWorker();
    auto budget = mainTracker->getOrCreateSharedBudget(mainOpCtx());
    auto* firstTracker = OperationMemoryUsageTracker::getIfExists(first.opCtx.get());
    auto* secondTracker = OperationMemoryUsageTracker::getIfExists(second.opCtx.get());

    // None of it a chunk.
    firstTracker->add(300);
    secondTracker->add(200);
    mainTracker->add(40);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);

    finish(first);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 300);
    finish(second);

    // Back on one thread: the main tracker holds all of it.
    ASSERT_EQ(mainTracker->inUseTrackedMemoryBytes(), 540);
    ASSERT_EQ(mainTracker->inUseUniqueMemoryBytes(), 540);
    mainTracker->add(-540);
}

/**
 * The last worker can be released while the main tracker is stashed, as when a cursor is killed.
 * The main tracker takes over the totals, and the next opCtx shows them.
 */
TEST_F(SharedBudgetTest, LastLeaseReleasedWhileTheMainTrackerIsStashedHandsItTheTotals) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    QueryKnobGuardForTest curOpChunk{
        mainOpCtx(), "internalQueryMaxWriteToCurOpMemoryUsageBytes", 1};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto worker = makeWorker();
    auto* workerTracker = OperationMemoryUsageTracker::getIfExists(worker.opCtx.get());

    // The worker holds 70, the main tracker released 20 of them: its figure is -20.
    workerTracker->add(70);
    mainTracker->add(-20);
    auto stashed = OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(mainOpCtx());
    ASSERT_EQ(stashed, mainTracker);

    // The last lease ends with nothing attached.
    finish(worker);

    // The main tracker holds the operation's total and peak.
    ASSERT_EQ(stashed->inUseTrackedMemoryBytes(), 50);
    ASSERT_EQ(stashed->inUseUniqueMemoryBytes(), 50);
    ASSERT_EQ(stashed->peakTrackedMemoryBytes(), 70);

    auto client = getServiceContext()->getService()->makeClient("getMore");
    auto nextOpCtx = client->makeOperationContext();
    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(nextOpCtx.get(), std::move(stashed));
    ASSERT_EQ(CurOp::get(nextOpCtx.get())->getInUseTrackedMemoryBytes(), 50);
    ASSERT_EQ(CurOp::get(nextOpCtx.get())->getPeakTrackedMemoryBytes(), 70);

    // On one thread again: the strict check is back.
    ASSERT_TASSERT_CODE(mainTracker->add(-51), 6128100);
    mainTracker->add(51);
    mainTracker->add(-50);
    ASSERT_EQ(CurOp::get(nextOpCtx.get())->getInUseTrackedMemoryBytes(), 0);
}

/**
 * The CurOp chunks apply to the operation's total, not to the figure of the thread that changed it.
 */
TEST_F(SharedBudgetTest, CurOpIsReportedInChunksOfTheOperationTotal) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    QueryKnobGuardForTest curOpChunk{
        mainOpCtx(), "internalQueryMaxWriteToCurOpMemoryUsageBytes", 1000};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto worker = makeWorker();
    auto* workerTracker = OperationMemoryUsageTracker::getIfExists(worker.opCtx.get());
    auto curOpBytes = [&] {
        return CurOp::get(mainOpCtx())->getInUseTrackedMemoryBytes();
    };

    // Below a chunk: not reported.
    mainTracker->add(500);
    ASSERT_EQ(curOpBytes(), 0);

    // The worker's 600 is below a chunk too, but the total is over one.
    workerTracker->add(600);
    ASSERT_EQ(curOpBytes(), 1100);

    // The worker's figure goes below zero and the total below the boundary: reported.
    workerTracker->add(-700);
    ASSERT_EQ(workerTracker->inUseTrackedMemoryBytes(), -100);
    ASSERT_EQ(curOpBytes(), 400);

    // Within the chunk now: not reported.
    mainTracker->add(100);
    ASSERT_EQ(curOpBytes(), 400);

    // Back to zero is always reported.
    mainTracker->add(-600);
    ASSERT_EQ(workerTracker->inUseTrackedMemoryBytes(), -100);
    ASSERT_EQ(curOpBytes(), 0);

    // The worker's own CurOp is not reported on.
    ASSERT_EQ(CurOp::get(worker.opCtx.get())->getInUseTrackedMemoryBytes(), 0);
    workerTracker->add(100);
    finish(worker);
}

TEST_F(SharedBudgetTest, TrackerIsStashedOnceItsWorkersAreReleased) {
    auto worker = makeWorker();
    finish(worker);

    auto stashed = OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(mainOpCtx());
    ASSERT_TRUE(stashed);
    ASSERT_FALSE(OperationMemoryUsageTracker::hasTrackerOnOpCtx(mainOpCtx()));
}

/**
 * Reconnecting a tracker that is already connected is a bug of the caller.
 */
TEST_F(SharedBudgetTest, ConnectingTwiceFails) {
    auto tracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto budget = tracker->getOrCreateSharedBudget(mainOpCtx());
    ASSERT_TASSERT_CODE(tracker->connectToSharedBudget(mainOpCtx(), budget), 13556104);
}

TEST_F(SharedBudgetTest, DisconnectingATrackerThatIsNotConnectedFails) {
    auto tracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    ASSERT_TASSERT_CODE(tracker->disconnectFromSharedBudget(), 13556101);
}

/**
 * Ending the scope of a worker that still holds bytes does not fail, and disconnects the main
 * tracker.
 */
TEST_F(SharedBudgetTest, WorkerHoldingBytesWhenItsScopeEndsDoesNotFail) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto worker = makeWorker();
    auto budget = mainTracker->getOrCreateSharedBudget(mainOpCtx());
    OperationMemoryUsageTracker::getIfExists(worker.opCtx.get())->add(10);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 10);

    worker.scope.reset();

    auto next = mainTracker->getOrCreateSharedBudget(mainOpCtx());
    ASSERT_NE(next, budget);
}

TEST_F(SharedBudgetTest, TryDisconnectingATrackerThatIsNotConnectedDoesNotThrow) {
    auto tracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    ASSERT_FALSE(tracker->tryDisconnectFromSharedBudget());
}

TEST_F(SharedBudgetTest, TryDisconnectingReportsABudgetBelowZero) {
    QueryKnobGuardForTest chunk{
        mainOpCtx(), "internalQueryMemoryUsageSharedBudgetSyncChunkBytes", 1};
    auto tracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx());
    auto budget = tracker->getOrCreateSharedBudget(mainOpCtx());

    // Below zero once every worker is gone: more was released than charged.
    budget->sync(-10);
    ASSERT_FALSE(tracker->tryDisconnectFromSharedBudget());

    // Disconnected all the same.
    ASSERT_NE(tracker->getOrCreateSharedBudget(mainOpCtx()), budget);
}


}  // namespace
}  // namespace mongo
