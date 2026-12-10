// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/batched_enrichment_stage.h"

#include "mongo/db/exec/agg/mock_stage.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/document_value_test_util.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/pipeline/change_stream_invalidation_info.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/query/await_data_state.h"
#include "mongo/db/query/query_test_service_context.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/intrusive_counter.h"

#include <functional>
#include <string>
#include <vector>

namespace mongo::exec::agg {
namespace {

using Limits = BatchedEnrichmentStage::Limits;

// Concrete BatchedEnrichmentStage used to drive the base loop in isolation: records the
// begin/close hook calls, asserts the enrich() contract (called only while a scope is open), and
// applies a configurable per-event transform.
class EnrichmentStageMock : public BatchedEnrichmentStage {
public:
    EnrichmentStageMock(const boost::intrusive_ptr<ExpressionContext>& expCtx, Limits limits)
        : BatchedEnrichmentStage("$mockEnrich",
                                 expCtx,
                                 limits,
                                 BatchedEnrichmentStatsRecorder::makeNoopRecorder_forTest()) {}

    // The transform applied to each data event in enrich(). Defaults to tagging it 'enriched:
    // true'. Returning boost::none drops the event.
    std::function<boost::optional<Document>(Document)> enrichFn = [](Document d) {
        MutableDocument md(std::move(d));
        md.addField("enriched", Value(true));
        return md.freeze();
    };

    // Optional output cap: when set, its return value is the remaining emit budget (boost::none =
    // unbounded, 0 = stop). Drives both the fill cap and the stop condition.
    std::function<boost::optional<size_t>()> remainingFn;

    int beginCalls = 0;
    int closeCalls = 0;
    int enrichCalls = 0;
    int exhaustedCalls = 0;
    bool scopeOpen = false;

protected:
    void beginBatch() override {
        // Only one scope is ever open at a time; this guards that invariant directly.
        ASSERT_FALSE(scopeOpen) << "beginBatch() called while a scope was already open";
        scopeOpen = true;
        ++beginCalls;
    }
    void closeBatch() noexcept override {
        scopeOpen = false;
        ++closeCalls;
    }
    boost::optional<Document> enrich(Document event) override {
        ASSERT_TRUE(scopeOpen) << "enrich() called outside an open scope";
        ++enrichCalls;
        return enrichFn(std::move(event));
    }
    boost::optional<size_t> remainingDocumentsToEmit() const override {
        return remainingFn ? remainingFn() : boost::none;
    }
    void onExhausted() override {
        ++exhaustedCalls;
    }
};

// A source stage that yields a fixed sequence of data events and then throws (instead of ever
// reaching EOF), simulating ChangeStreamCheckInvalidateStage's queue-an-event-then-throw protocol.
class ThrowingSourceStage : public Stage {
public:
    ThrowingSourceStage(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                        std::vector<Document> docs,
                        std::function<void()> throwFn)
        : Stage("$mockThrowingSource", expCtx),
          _docs(std::move(docs)),
          _throwFn(std::move(throwFn)) {}

protected:
    GetNextResult doGetNext() override {
        if (_index < _docs.size()) {
            return GetNextResult(Document(_docs[_index++]));
        }
        _throwFn();
        MONGO_UNREACHABLE;
    }

private:
    std::vector<Document> _docs;
    size_t _index = 0;
    std::function<void()> _throwFn;
};

class BatchedEnrichmentStageTest : public unittest::Test {
protected:
    boost::intrusive_ptr<EnrichmentStageMock> makeStage(boost::intrusive_ptr<MockStage> source,
                                                        Limits limits) {
        auto stage = make_intrusive<EnrichmentStageMock>(_expCtx, limits);
        MockStage::setSource_forTest(stage, source.get());
        _source = std::move(source);  // keep the source alive for the stage's lifetime
        return stage;
    }

    // A generous, never-tripped set of caps unless a test overrides one.
    Limits looseLimits() const {
        return Limits{
            .maxInputEvents = 1000, .maxInputBytes = 1024 * 1024, .maxOutputBytes = 1024 * 1024};
    }

    static Document dataEvent(int id) {
        return Document{{"_id", id}};
    }

    static Document controlEvent(int id) {
        MutableDocument md;
        md.addField("_id", Value(id));
        md.metadata().setChangeStreamControlEvent(
            DocumentMetadataFields::ChangeStreamControlEventType::kTopology);
        return md.freeze();
    }

    // Drains the stage to EOF, returning the emitted results in order. Asserts no scope is left
    // open and the begin/close hooks are balanced at the end.
    std::vector<GetNextResult> drainToEOF(EnrichmentStageMock& stage) {
        std::vector<GetNextResult> out;
        while (true) {
            auto next = stage.getNext();
            if (next.isEOF()) {
                break;
            }
            ASSERT_TRUE(next.isAdvanced() || next.isAdvancedControlDocument());
            out.push_back(std::move(next));
        }
        ASSERT_FALSE(stage.scopeOpen);
        ASSERT_EQ(stage.beginCalls, stage.closeCalls);
        return out;
    }

    boost::intrusive_ptr<ExpressionContext> _expCtx = make_intrusive<ExpressionContextForTest>();
    boost::intrusive_ptr<MockStage> _source;
};

using BatchedEnrichmentStageDeathTest = BatchedEnrichmentStageTest;

DEATH_TEST_REGEX_F(BatchedEnrichmentStageDeathTest, ZeroMaxInputEventsTasserts, "12916800") {
    auto limits = looseLimits();
    limits.maxInputEvents = 0;
    make_intrusive<EnrichmentStageMock>(_expCtx, limits);
}

DEATH_TEST_REGEX_F(BatchedEnrichmentStageDeathTest, ZeroMaxInputBytesTasserts, "12916801") {
    auto limits = looseLimits();
    limits.maxInputBytes = 0;
    make_intrusive<EnrichmentStageMock>(_expCtx, limits);
}

DEATH_TEST_REGEX_F(BatchedEnrichmentStageDeathTest, ZeroMaxOutputBytesTasserts, "12916802") {
    auto limits = looseLimits();
    limits.maxOutputBytes = 0;
    make_intrusive<EnrichmentStageMock>(_expCtx, limits);
}

TEST_F(BatchedEnrichmentStageTest, EnrichesAllEventsInArrivalOrderInOneScope) {
    auto source = MockStage::createForTest(
        std::vector<Document>{dataEvent(1), dataEvent(2), dataEvent(3)}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());

    auto out = drainToEOF(*stage);

    ASSERT_EQ(out.size(), 3u);
    for (size_t i = 0; i < out.size(); ++i) {
        ASSERT_EQ(out[i].getDocument()["_id"].getInt(), static_cast<int>(i) + 1);
        ASSERT_TRUE(out[i].getDocument()["enriched"].getBool());
    }
    // All three enriched under a single scope, opened and closed once.
    ASSERT_EQ(stage->beginCalls, 1);
    ASSERT_EQ(stage->closeCalls, 1);
    ASSERT_EQ(stage->enrichCalls, 3);
}

TEST_F(BatchedEnrichmentStageTest, MaxEventsOfOneEnrichesEachEventInItsOwnScope) {
    auto source = MockStage::createForTest(
        std::vector<Document>{dataEvent(1), dataEvent(2), dataEvent(3)}, _expCtx);
    auto limits = looseLimits();
    limits.maxInputEvents = 1;
    auto stage = makeStage(std::move(source), limits);

    auto out = drainToEOF(*stage);

    ASSERT_EQ(out.size(), 3u);
    // Batch-of-1: one fill -> one enrich scope -> one drain, per event.
    ASSERT_EQ(stage->beginCalls, 3);
    ASSERT_EQ(stage->closeCalls, 3);
    ASSERT_EQ(stage->enrichCalls, 3);
}

TEST_F(BatchedEnrichmentStageTest, AwaitingInsertsFlushesFirstEventThenBatchesOnceFlagClears) {
    // Models the real getMore lifecycle. Entering the batch, 'shouldWaitForInserts' is set: the
    // stage must not accumulate: each buffered event has to reach the top of the pipeline so
    // getMore can observe it and clear the flag, mirroring what CursorStage does one stage lower.
    // Otherwise the fill would block on the insert notifier until 'maxInputEvents' events arrive,
    // turning per-event latency into per-batch latency. getMore then clears the flag the moment it
    // delivers that first event, so the events still available are batched normally from there on.
    auto source = MockStage::createForTest(
        std::vector<Document>{dataEvent(1), dataEvent(2), dataEvent(3)}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());
    awaitDataState(_expCtx->getOperationContext()).shouldWaitForInserts = true;

    // First getNext: despite batchSize of 100, the guard stops the fill after one event, so it is
    // enriched alone in its own scope. Contrast EnrichesAllEventsInArrivalOrderInOneScope (flag
    // unset), where the identical input enriches all three under a single scope on this call.
    auto first = stage->getNext();
    ASSERT_TRUE(first.isAdvanced());
    ASSERT_EQ(first.getDocument()["_id"].getInt(), 1);
    ASSERT_TRUE(first.getDocument()["enriched"].getBool());
    ASSERT_EQ(stage->enrichCalls, 1);
    ASSERT_EQ(stage->beginCalls, 1);

    // getMore clears the flag once the first event has been delivered.
    awaitDataState(_expCtx->getOperationContext()).shouldWaitForInserts = false;

    // The two remaining events are now batched together under a single scope.
    auto out = drainToEOF(*stage);
    ASSERT_EQ(out.size(), 2u);
    ASSERT_EQ(out[0].getDocument()["_id"].getInt(), 2);
    ASSERT_EQ(out[1].getDocument()["_id"].getInt(), 3);

    // Three events enriched total, across two scopes: one for the awaited first event, then one for
    // the batched remainder.
    ASSERT_EQ(stage->enrichCalls, 3);
    ASSERT_EQ(stage->beginCalls, 2);
    ASSERT_EQ(stage->closeCalls, 2);
}

TEST_F(BatchedEnrichmentStageTest, MaxInputBytesStopsFillButAlwaysAdmitsAtLeastOneEvent) {
    auto source = MockStage::createForTest(
        std::vector<Document>{dataEvent(1), dataEvent(2), dataEvent(3), dataEvent(4)}, _expCtx);
    auto limits = looseLimits();
    // A byte budget far below a single event's size forces one event per fill (batch-of-1 by
    // bytes).
    limits.maxInputBytes = 1;
    auto stage = makeStage(std::move(source), limits);

    auto out = drainToEOF(*stage);

    ASSERT_EQ(out.size(), 4u);
    // Each event is admitted alone (>= 1 guarantee), so four separate scopes.
    ASSERT_EQ(stage->beginCalls, 4);
    ASSERT_EQ(stage->closeCalls, 4);
    ASSERT_EQ(stage->enrichCalls, 4);
}

TEST_F(BatchedEnrichmentStageTest, MaxOutputBytesSuspendsMidInputAcrossMultipleScopes) {
    auto source = MockStage::createForTest(
        std::vector<Document>{dataEvent(1), dataEvent(2), dataEvent(3)}, _expCtx);
    auto limits = looseLimits();
    // One enriched event easily exceeds this, so the scope suspends after each event.
    limits.maxOutputBytes = 1;
    auto stage = makeStage(std::move(source), limits);

    auto out = drainToEOF(*stage);

    // All events still emitted in order despite suspending mid-input.
    ASSERT_EQ(out.size(), 3u);
    for (size_t i = 0; i < out.size(); ++i) {
        ASSERT_EQ(out[i].getDocument()["_id"].getInt(), static_cast<int>(i) + 1);
    }
    // One fill batch of three, but the output cap forces three separate enrich scopes.
    ASSERT_EQ(stage->beginCalls, 3);
    ASSERT_EQ(stage->closeCalls, 3);
    ASSERT_EQ(stage->enrichCalls, 3);
}

TEST_F(BatchedEnrichmentStageTest, OversizedSingleEventIsEnrichedAsABatchOfOne) {
    auto source = MockStage::createForTest(std::vector<Document>{dataEvent(1)}, _expCtx);
    auto limits = looseLimits();
    limits.maxInputBytes = 1;
    limits.maxOutputBytes = 1;
    auto stage = makeStage(std::move(source), limits);

    auto out = drainToEOF(*stage);

    ASSERT_EQ(out.size(), 1u);
    ASSERT_TRUE(out[0].getDocument()["enriched"].getBool());
    ASSERT_EQ(stage->beginCalls, 1);
    ASSERT_EQ(stage->closeCalls, 1);
    ASSERT_EQ(stage->enrichCalls, 1);
}

TEST_F(BatchedEnrichmentStageTest, ControlEventsPassThroughInOrderWithoutEnteringEnrich) {
    std::deque<GetNextResult> results;
    results.emplace_back(dataEvent(1));
    results.emplace_back(GetNextResult::makeAdvancedControlDocument(controlEvent(2)));
    results.emplace_back(dataEvent(3));
    auto source = MockStage::createForTest(std::move(results), _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());

    auto out = drainToEOF(*stage);

    ASSERT_EQ(out.size(), 3u);
    // Data event: enriched and advanced.
    ASSERT_TRUE(out[0].isAdvanced());
    ASSERT_TRUE(out[0].getDocument()["enriched"].getBool());
    // Control event: passed through untouched, still a control document, not enriched.
    ASSERT_TRUE(out[1].isAdvancedControlDocument());
    ASSERT_TRUE(out[1].getDocument().metadata().isChangeStreamControlEvent());
    ASSERT_TRUE(out[1].getDocument()["enriched"].missing());
    // Third data event: enriched.
    ASSERT_TRUE(out[2].isAdvanced());
    ASSERT_TRUE(out[2].getDocument()["enriched"].getBool());
    // Two windows ([d1] then [d3], split by the control boundary); only the data events enriched.
    ASSERT_EQ(stage->beginCalls, 2);
    ASSERT_EQ(stage->closeCalls, 2);
    ASSERT_EQ(stage->enrichCalls, 2);
}

TEST_F(BatchedEnrichmentStageTest, FillStopsAtControlEventBoundary) {
    // A control event ends the current fill: events after it are not buffered into the same window,
    // so the control acts as a batch boundary even when no cap trips. With caps loose, [d1, c2]
    // form the first window and [d3, d4] the second -> two enrich scopes (one window without the
    // boundary).
    std::deque<GetNextResult> results;
    results.emplace_back(dataEvent(1));
    results.emplace_back(GetNextResult::makeAdvancedControlDocument(controlEvent(2)));
    results.emplace_back(dataEvent(3));
    results.emplace_back(dataEvent(4));
    auto source = MockStage::createForTest(std::move(results), _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());

    auto out = drainToEOF(*stage);

    ASSERT_EQ(out.size(), 4u);
    ASSERT_EQ(out[0].getDocument()["_id"].getInt(), 1);
    ASSERT_TRUE(out[1].isAdvancedControlDocument());
    ASSERT_EQ(out[2].getDocument()["_id"].getInt(), 3);
    ASSERT_EQ(out[3].getDocument()["_id"].getInt(), 4);
    // The control event forced a boundary: window [d1] then window [d3, d4] (c2 is the boundary,
    // not enriched), so two scopes and three enriched events.
    ASSERT_EQ(stage->beginCalls, 2);
    ASSERT_EQ(stage->closeCalls, 2);
    ASSERT_EQ(stage->enrichCalls, 3);
}

TEST_F(BatchedEnrichmentStageTest, ControlEventMidWindowSurfacesOnlyAfterBufferedDataDrains) {
    // Two data events are buffered and enriched before a control event arrives mid-stream. The
    // control must surface in arrival order, only after both enriched data events have drained, and
    // the data event after it is enriched in a fresh window.
    std::deque<GetNextResult> results;
    results.emplace_back(dataEvent(1));
    results.emplace_back(dataEvent(2));
    results.emplace_back(GetNextResult::makeAdvancedControlDocument(controlEvent(3)));
    results.emplace_back(dataEvent(4));
    auto source = MockStage::createForTest(std::move(results), _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());

    auto out = drainToEOF(*stage);

    ASSERT_EQ(out.size(), 4u);
    ASSERT_TRUE(out[0].isAdvanced());
    ASSERT_EQ(out[0].getDocument()["_id"].getInt(), 1);
    ASSERT_TRUE(out[0].getDocument()["enriched"].getBool());
    ASSERT_TRUE(out[1].isAdvanced());
    ASSERT_EQ(out[1].getDocument()["_id"].getInt(), 2);
    ASSERT_TRUE(out[1].getDocument()["enriched"].getBool());
    // Control surfaces third, untouched, only after the two buffered data events drained.
    ASSERT_TRUE(out[2].isAdvancedControlDocument());
    ASSERT_EQ(out[2].getDocument()["_id"].getInt(), 3);
    ASSERT_TRUE(out[2].getDocument()["enriched"].missing());
    ASSERT_TRUE(out[3].isAdvanced());
    ASSERT_EQ(out[3].getDocument()["_id"].getInt(), 4);
    ASSERT_TRUE(out[3].getDocument()["enriched"].getBool());
    // Two windows: [d1, d2] before the control boundary, then [d4]. Control never enriched.
    ASSERT_EQ(stage->beginCalls, 2);
    ASSERT_EQ(stage->closeCalls, 2);
    ASSERT_EQ(stage->enrichCalls, 3);
}

TEST_F(BatchedEnrichmentStageTest, PauseMidWindowSurfacesOnlyAfterBufferedDataDrains) {
    // A pause arriving mid-stream shares the non-advanced code path with control events: two data
    // events are buffered and enriched, and the pause surfaces in arrival order only after both
    // drain, with the event after it enriched in a fresh window.
    std::deque<GetNextResult> results;
    results.emplace_back(dataEvent(1));
    results.emplace_back(dataEvent(2));
    results.push_back(GetNextResult::makePauseExecution());
    results.emplace_back(dataEvent(4));
    auto source = MockStage::createForTest(std::move(results), _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());

    auto e1 = stage->getNext();
    ASSERT_TRUE(e1.isAdvanced());
    ASSERT_EQ(e1.getDocument()["_id"].getInt(), 1);
    ASSERT_TRUE(e1.getDocument()["enriched"].getBool());

    auto e2 = stage->getNext();
    ASSERT_TRUE(e2.isAdvanced());
    ASSERT_EQ(e2.getDocument()["_id"].getInt(), 2);

    // Pause surfaces only after the two buffered data events drained.
    ASSERT_TRUE(stage->getNext().isPaused());

    auto e4 = stage->getNext();
    ASSERT_TRUE(e4.isAdvanced());
    ASSERT_EQ(e4.getDocument()["_id"].getInt(), 4);
    ASSERT_TRUE(e4.getDocument()["enriched"].getBool());

    ASSERT_TRUE(stage->getNext().isEOF());
    // Two windows: [d1, d2] before the pause boundary, then [d4]. Pause never enriched.
    ASSERT_EQ(stage->beginCalls, 2);
    ASSERT_EQ(stage->closeCalls, 2);
    ASSERT_EQ(stage->enrichCalls, 3);
    ASSERT_FALSE(stage->scopeOpen);
}

TEST_F(BatchedEnrichmentStageTest, EmptyBufferPropagatesPauseUntouched) {
    std::deque<GetNextResult> results;
    results.push_back(GetNextResult::makePauseExecution());
    results.emplace_back(dataEvent(1));
    auto source = MockStage::createForTest(std::move(results), _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());

    // First call: nothing buffered, upstream pauses -> propagate pause untouched, no scope opened.
    auto first = stage->getNext();
    ASSERT_TRUE(first.isPaused());
    ASSERT_EQ(stage->beginCalls, 0);
    ASSERT_EQ(stage->closeCalls, 0);
    ASSERT_EQ(stage->enrichCalls, 0);

    // Subsequent calls drain the now-available event.
    auto second = stage->getNext();
    ASSERT_TRUE(second.isAdvanced());
    ASSERT_EQ(second.getDocument()["_id"].getInt(), 1);
}

TEST_F(BatchedEnrichmentStageTest, EmptyBufferPropagatesEOF) {
    auto source = MockStage::createForTest(std::deque<GetNextResult>{}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->beginCalls, 0);
    ASSERT_EQ(stage->closeCalls, 0);
    ASSERT_EQ(stage->enrichCalls, 0);
}

TEST_F(BatchedEnrichmentStageTest, EnrichThrowClosesScopeAndPropagates) {
    auto source =
        MockStage::createForTest(std::vector<Document>{dataEvent(1), dataEvent(2)}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());
    stage->enrichFn = [](Document) -> boost::optional<Document> {
        uasserted(ErrorCodes::InternalError, "simulated enrich failure");
    };

    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::InternalError);
    // The ScopeGuard ran closeBatch() on the throwing path, so no scope is left open.
    ASSERT_FALSE(stage->scopeOpen);
    ASSERT_EQ(stage->beginCalls, 1);
    ASSERT_EQ(stage->closeCalls, 1);
    // The throw originated in enrich() (not beginBatch() or elsewhere): exactly one enrich attempt.
    ASSERT_EQ(stage->enrichCalls, 1);
}

TEST_F(BatchedEnrichmentStageTest, BufferedMemoryIsTrackedAndReturnsToZeroWhenDrained) {
    auto source = MockStage::createForTest(
        std::vector<Document>{dataEvent(1), dataEvent(2), dataEvent(3)}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());

    ASSERT_EQ(stage->bufferedMemoryBytes_forTest(), 0);

    // The first getNext() fills and enriches all three under the loose caps and emits one; the
    // other two enriched events stay buffered, so tracked memory must be positive mid-flight.
    // Sampling here (not just at the ends) catches a trackPush/trackPop sign error that would still
    // net to zero across a full drain.
    auto first = stage->getNext();
    ASSERT_TRUE(first.isAdvanced());
    const int64_t inFlightBytes = stage->bufferedMemoryBytes_forTest();
    ASSERT_GT(inFlightBytes, 0);

    int emitted = 1;
    while (true) {
        auto next = stage->getNext();
        if (next.isEOF()) {
            break;
        }
        ASSERT_TRUE(next.isAdvanced());
        ++emitted;
    }
    ASSERT_EQ(emitted, 3);

    // Fully drained: nothing remains buffered, and the peak covered the mid-flight high-water mark.
    ASSERT_EQ(stage->bufferedMemoryBytes_forTest(), 0);
    ASSERT_GE(stage->peakBufferedMemoryBytes_forTest(), inFlightBytes);
    // One window enriched all three, opened and closed once.
    ASSERT_EQ(stage->beginCalls, 1);
    ASSERT_EQ(stage->closeCalls, 1);
    ASSERT_EQ(stage->enrichCalls, 3);
}

TEST_F(BatchedEnrichmentStageTest, MemoryTrackerRebindsToNewOperationAcrossGetMoreOpCtxSwap) {
    // Regression test for the getMore crash that reverted the reland: the stage's memory tracker
    // kept its base pointed at the first operation's memory tracker, which dangled once that
    // operation context was destroyed at the end of a getMore. On the multi-cursor $$SEARCH_META
    // path the operation tracker is NOT carried across the swap (unlike a ClientCursorPin cursor),
    // so the next add() through the stale base wrote into freed memory and crashed. detach()/
    // reattach() must drop the base before the old operation dies and re-bind to the new one.
    //
    // This test buffers events under one operation, destroys it, reattaches to a fresh operation,
    // and finishes draining -- asserting the accounting follows the new operation and nothing
    // dangles. Requires featureFlagQueryMemoryTracking (default-on, not FCV-gated) so a base
    // operation tracker exists at all.
    QueryTestServiceContext serviceContext;

    // Pre-declare the second operation context so it outlives 'stage' at scope exit; the tracker
    // holds a non-owning base pointer, so the operation tracker must not be freed before the stage.
    ServiceContext::UniqueOperationContext opCtxB;

    auto opCtxA = serviceContext.makeOperationContext();
    auto expCtx = make_intrusive<ExpressionContextForTest>(opCtxA.get());
    auto source = MockStage::createForTest(
        std::vector<Document>{dataEvent(1), dataEvent(2), dataEvent(3)}, expCtx);
    auto stage = make_intrusive<EnrichmentStageMock>(expCtx, looseLimits());
    MockStage::setSource_forTest(stage, source.get());
    _source = source;  // keep the source alive for the stage's lifetime

    // Emit one event: the loose caps enrich all three in one window, so two stay buffered and the
    // tracked bytes roll up onto opCtxA's operation memory tracker.
    auto first = stage->getNext();
    ASSERT_TRUE(first.isAdvanced());
    ASSERT_EQ(first.getDocument()["_id"].getInt(), 1);
    const int64_t buffered = stage->bufferedMemoryBytes_forTest();
    ASSERT_GT(buffered, 0);
    ASSERT_TRUE(OperationMemoryUsageTracker::hasTrackerOnOpCtx(opCtxA.get()));
    {
        // The first operation's tracker reflects the buffered bytes. Peeking by moving it off and
        // back does not disturb the stage's base, which points at the same object.
        auto opTrackerA = OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(opCtxA.get());
        ASSERT_TRUE(opTrackerA);
        ASSERT_EQ(opTrackerA->inUseTrackedMemoryBytes(), buffered);
        OperationMemoryUsageTracker::attachToOpCtxIfAvailable(opCtxA.get(), std::move(opTrackerA));
    }

    // The getMore boundary: detach, then destroy the first operation context (and with it its
    // operation memory tracker). Pre-fix the stage's tracker base still pointed here.
    stage->detachFromOperationContext();
    opCtxA.reset();

    // Reattach to a brand-new operation, as the $search results pipeline does on the next getMore.
    opCtxB = serviceContext.makeOperationContext();
    expCtx->setOperationContext(opCtxB.get());
    stage->reattachToOperationContext(opCtxB.get());

    // Accounting followed the swap: the buffered bytes are unchanged and now roll up onto the new
    // operation's tracker, not the destroyed one.
    ASSERT_EQ(stage->bufferedMemoryBytes_forTest(), buffered);
    ASSERT_TRUE(OperationMemoryUsageTracker::hasTrackerOnOpCtx(opCtxB.get()));
    {
        auto opTrackerB = OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(opCtxB.get());
        ASSERT_TRUE(opTrackerB);
        ASSERT_EQ(opTrackerB->inUseTrackedMemoryBytes(), buffered);
        OperationMemoryUsageTracker::attachToOpCtxIfAvailable(opCtxB.get(), std::move(opTrackerB));
    }

    // Draining touches the (rebound) tracker on every pop; pre-fix that wrote through a dangling
    // base into freed memory. It must finish cleanly, return the remaining events in order, and
    // settle back to zero.
    int expectedId = 2;
    int emitted = 1;
    while (true) {
        auto next = stage->getNext();
        if (next.isEOF()) {
            break;
        }
        ASSERT_TRUE(next.isAdvanced());
        ASSERT_EQ(next.getDocument()["_id"].getInt(), expectedId++);
        ++emitted;
    }
    ASSERT_EQ(emitted, 3);
    ASSERT_EQ(stage->bufferedMemoryBytes_forTest(), 0);
}

TEST_F(BatchedEnrichmentStageTest,
       PendingChangeStreamInvalidatedDrainsBufferedEventsBeforeRethrow) {
    // Mirrors ChangeStreamCheckInvalidateStage's real protocol: it returns an "invalidate" event
    // (here, just another data event as far as this stage cares) on one call, then throws
    // ChangeStreamInvalidated on the next. fillBatch() must not lose the two already-buffered
    // events underneath that throw; they must still reach the caller, enriched, before the
    // exception surfaces.
    auto invalidateToken = BSON("_data" << "some-invalidate-token");
    auto source = make_intrusive<ThrowingSourceStage>(
        _expCtx, std::vector<Document>{dataEvent(1), dataEvent(2)}, [invalidateToken] {
            uasserted(ChangeStreamInvalidationInfo(invalidateToken),
                      "simulated change stream invalidate");
        });
    auto stage = make_intrusive<EnrichmentStageMock>(_expCtx, looseLimits());
    MockStage::setSource_forTest(stage, source.get());

    auto e1 = stage->getNext();
    ASSERT_TRUE(e1.isAdvanced());
    ASSERT_EQ(e1.getDocument()["_id"].getInt(), 1);
    ASSERT_TRUE(e1.getDocument()["enriched"].getBool());

    auto e2 = stage->getNext();
    ASSERT_TRUE(e2.isAdvanced());
    ASSERT_EQ(e2.getDocument()["_id"].getInt(), 2);
    ASSERT_TRUE(e2.getDocument()["enriched"].getBool());

    // Only once both buffered events have drained does the exception surface, with its extra info
    // (the resume token getmore_cmd.cpp needs) intact.
    try {
        stage->getNext();
        FAIL("expected ChangeStreamInvalidated to be thrown");
    } catch (const ExceptionFor<ErrorCodes::ChangeStreamInvalidated>& ex) {
        auto extraInfo = ex.extraInfo<ChangeStreamInvalidationInfo>();
        ASSERT_TRUE(extraInfo);
        ASSERT_BSONOBJ_EQ(extraInfo->getInvalidateResumeToken(), invalidateToken);
    }

    ASSERT_FALSE(stage->scopeOpen);
    ASSERT_EQ(stage->beginCalls, 1);
    ASSERT_EQ(stage->closeCalls, 1);
    ASSERT_EQ(stage->enrichCalls, 2);
}

TEST_F(BatchedEnrichmentStageTest, PendingCloseChangeStreamDrainsBufferedEventsBeforeRethrow) {
    // Same hazard, different code: CloseChangeStream carries no extra info, but must still let
    // already-buffered events drain first.
    auto source =
        make_intrusive<ThrowingSourceStage>(_expCtx, std::vector<Document>{dataEvent(1)}, [] {
            uasserted(ErrorCodes::CloseChangeStream, "simulated close change stream");
        });
    auto stage = make_intrusive<EnrichmentStageMock>(_expCtx, looseLimits());
    MockStage::setSource_forTest(stage, source.get());

    auto e1 = stage->getNext();
    ASSERT_TRUE(e1.isAdvanced());
    ASSERT_EQ(e1.getDocument()["_id"].getInt(), 1);
    ASSERT_TRUE(e1.getDocument()["enriched"].getBool());

    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::CloseChangeStream);
    ASSERT_FALSE(stage->scopeOpen);
    ASSERT_EQ(stage->beginCalls, 1);
    ASSERT_EQ(stage->closeCalls, 1);
    ASSERT_EQ(stage->enrichCalls, 1);
}

TEST_F(BatchedEnrichmentStageTest, PendingExceptionWithNothingBufferedRethrowsImmediately) {
    // Edge case: the exception fires on the very first upstream pull, with nothing buffered ahead
    // of it. No scope should ever be opened.
    auto source = make_intrusive<ThrowingSourceStage>(_expCtx, std::vector<Document>{}, [] {
        uasserted(ErrorCodes::CloseChangeStream, "simulated close change stream");
    });
    auto stage = make_intrusive<EnrichmentStageMock>(_expCtx, looseLimits());
    MockStage::setSource_forTest(stage, source.get());

    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::CloseChangeStream);
    ASSERT_FALSE(stage->scopeOpen);
    ASSERT_EQ(stage->beginCalls, 0);
    ASSERT_EQ(stage->closeCalls, 0);
    ASSERT_EQ(stage->enrichCalls, 0);
}

TEST_F(BatchedEnrichmentStageTest, InterruptIsCheckedAndPropagates) {
    // ExpressionContext::checkForInterrupt() throttles to an actual opCtx check every 128 calls, so
    // process enough events that the periodic check fires (whether during fill's upstream pulls or
    // the per-iteration check in the enrich loop) and the interrupt propagates as a throw. No scope
    // is leaked regardless of where it fires (the close-on-throw path is covered separately by
    // EnrichThrowClosesScope).
    constexpr int kNumEvents = 300;
    std::vector<Document> docs;
    docs.reserve(kNumEvents);
    for (int i = 0; i < kNumEvents; ++i) {
        docs.push_back(dataEvent(i));
    }
    auto limits = looseLimits();
    limits.maxInputEvents = kNumEvents + 1;
    auto stage = makeStage(MockStage::createForTest(docs, _expCtx), limits);

    _expCtx->getOperationContext()->markKilled(ErrorCodes::Interrupted);
    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::Interrupted);
    // Wherever the interrupt fired, no scope is left open and any opened scope was closed (the
    // exact counts depend on interrupt timing, but begin/close must balance).
    ASSERT_FALSE(stage->scopeOpen);
    ASSERT_EQ(stage->beginCalls, stage->closeCalls);
}

TEST_F(BatchedEnrichmentStageTest, DroppedEventsAreNotEmitted) {
    auto source = MockStage::createForTest(
        std::vector<Document>{dataEvent(0), dataEvent(1), dataEvent(2), dataEvent(3)}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());
    // Drop odd _ids by returning boost::none; even _ids pass through.
    stage->enrichFn = [](Document d) -> boost::optional<Document> {
        if (d["_id"].getInt() % 2 != 0) {
            return boost::none;
        }
        return d;
    };

    auto out = drainToEOF(*stage);

    ASSERT_EQ(out.size(), 2u);
    ASSERT_EQ(out[0].getDocument()["_id"].getInt(), 0);
    ASSERT_EQ(out[1].getDocument()["_id"].getInt(), 2);
    // All four entered enrich (two dropped) under a single scope.
    ASSERT_EQ(stage->enrichCalls, 4);
    ASSERT_EQ(stage->beginCalls, 1);
    ASSERT_EQ(stage->closeCalls, 1);
}

TEST_F(BatchedEnrichmentStageTest, WholeWindowDroppedInOneFillReturnsEOF) {
    auto source = MockStage::createForTest(
        std::vector<Document>{dataEvent(1), dataEvent(2), dataEvent(3)}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());
    stage->enrichFn = [](Document) -> boost::optional<Document> {
        return boost::none;
    };

    auto out = drainToEOF(*stage);

    ASSERT_TRUE(out.empty());
    // One window enriched (and dropped) all three, opened/closed once, then EOF surfaced.
    ASSERT_EQ(stage->enrichCalls, 3);
    ASSERT_EQ(stage->beginCalls, 1);
    ASSERT_EQ(stage->closeCalls, 1);
    ASSERT_GTE(stage->exhaustedCalls, 1);
}

TEST_F(BatchedEnrichmentStageTest, WholeWindowDroppedAcrossFillsRefillsUntilEOF) {
    auto source = MockStage::createForTest(
        std::vector<Document>{dataEvent(1), dataEvent(2), dataEvent(3)}, _expCtx);
    auto limits = looseLimits();
    limits.maxInputEvents = 1;  // one event per fill -> a separate window each
    auto stage = makeStage(std::move(source), limits);
    stage->enrichFn = [](Document) -> boost::optional<Document> {
        return boost::none;
    };

    auto out = drainToEOF(*stage);

    ASSERT_TRUE(out.empty());
    // Each event fills+enriches(drops) in its own window; doGetNext() loops and refills until EOF.
    ASSERT_EQ(stage->enrichCalls, 3);
    ASSERT_EQ(stage->beginCalls, 3);
    ASSERT_EQ(stage->closeCalls, 3);
}

TEST_F(BatchedEnrichmentStageTest, EmitBudgetStopsAtCapAndDoesNotOverPullUpstream) {
    auto source = MockStage::createForTest(
        std::vector<Document>{dataEvent(1), dataEvent(2), dataEvent(3), dataEvent(4), dataEvent(5)},
        _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());
    int emitted = 0;
    stage->enrichFn = [&](Document d) -> boost::optional<Document> {
        ++emitted;
        return d;
    };
    // Budget of 2: allow two emits, then stop. The remaining allowance also caps the fill.
    stage->remainingFn = [&]() -> boost::optional<size_t> {
        return emitted >= 2 ? 0u : static_cast<size_t>(2 - emitted);
    };

    auto out = drainToEOF(*stage);

    ASSERT_EQ(out.size(), 2u);
    ASSERT_EQ(out[0].getDocument()["_id"].getInt(), 1);
    ASSERT_EQ(out[1].getDocument()["_id"].getInt(), 2);
    // The budget caps the fill, so only 2 events are pulled and enriched; 3,4,5 are never pulled
    // from upstream (they remain queued in the source), not pulled-then-discarded.
    ASSERT_EQ(stage->enrichCalls, 2);
    ASSERT_EQ(_source->size(), 3u);
    ASSERT_GTE(stage->exhaustedCalls, 1);
    ASSERT_FALSE(stage->scopeOpen);
}

TEST_F(BatchedEnrichmentStageTest, ZeroEmitBudgetAtStartReturnsEOFWithoutFillingOrEnriching) {
    auto source =
        MockStage::createForTest(std::vector<Document>{dataEvent(1), dataEvent(2)}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());
    stage->remainingFn = []() -> boost::optional<size_t> {
        return 0u;
    };

    ASSERT_TRUE(stage->getNext().isEOF());
    // Capped before any fill: nothing pulled, no scope opened, no event enriched.
    ASSERT_EQ(stage->enrichCalls, 0);
    ASSERT_EQ(stage->beginCalls, 0);
    ASSERT_GTE(stage->exhaustedCalls, 1);
    ASSERT_FALSE(stage->scopeOpen);
}

TEST_F(BatchedEnrichmentStageTest, OnExhaustedFiresWhenUpstreamReachesEOF) {
    auto source =
        MockStage::createForTest(std::vector<Document>{dataEvent(1), dataEvent(2)}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());

    auto out = drainToEOF(*stage);

    ASSERT_EQ(out.size(), 2u);
    ASSERT_GTE(stage->exhaustedCalls, 1);
}

}  // namespace
}  // namespace mongo::exec::agg
