// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/change_stream_batched_enrichment_stage.h"

#include "mongo/db/exec/agg/mock_stage.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/document_value_test_util.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/change_stream_invalidation_info.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/intrusive_counter.h"

#include <functional>
#include <string>
#include <vector>

namespace mongo::exec::agg {
namespace {

using Limits = BatchedEnrichmentStage::Limits;

// Concrete ChangeStreamBatchedEnrichmentStage used to drive the error-event protocol in isolation:
// records the begin/close hook calls, asserts the enrich() contract (called only while a scope is
// open), and applies a configurable per-event transform.
class ChangeStreamEnrichmentStageMock : public ChangeStreamBatchedEnrichmentStage {
public:
    ChangeStreamEnrichmentStageMock(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                    Limits limits)
        : ChangeStreamBatchedEnrichmentStage(
              "$mockCsEnrich",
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

    int beginCalls = 0;
    int closeCalls = 0;
    int enrichCalls = 0;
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

class ChangeStreamBatchedEnrichmentStageTest : public unittest::Test {
protected:
    boost::intrusive_ptr<ChangeStreamEnrichmentStageMock> makeStage(
        boost::intrusive_ptr<MockStage> source, Limits limits) {
        auto stage = make_intrusive<ChangeStreamEnrichmentStageMock>(_expCtx, limits);
        MockStage::setSource_forTest(stage, source.get());
        _source = std::move(source);  // keep the source alive for the stage's lifetime
        return stage;
    }

    // A generous, never-tripped set of caps unless a test overrides one.
    Limits looseLimits() const {
        return Limits{
            .maxInputEvents = 1000, .maxInputBytes = 1024 * 1024, .maxOutputBytes = 1024 * 1024};
    }

    // A change event carrying its resume token as both '_id' and single-element sort key.
    static Document csEvent(int id) {
        MutableDocument md(Document{{"_id", Document{{"_id", id}}}});
        md.metadata().setSortKey(Value(Document{{"_id", id}}), true);
        return md.freeze();
    }

    void enableErrorEvents() {
        DocumentSourceChangeStreamSpec spec;
        spec.setShowErrorsAsEvents(true);
        _expCtx->setChangeStreamSpec(spec);
    }

    // What the top '$_internalChangeStreamConvertErrors' stage does after each delivered result.
    void topClearsAfterDelivery() {
        _expCtx->clearActiveChangeStreamEvent();
        _expCtx->clearActiveChangeStreamErrorSource();
    }

    boost::intrusive_ptr<ExpressionContext> _expCtx = make_intrusive<ExpressionContextForTest>();
    boost::intrusive_ptr<MockStage> _source;
};

// The identity re-recording in the change stream layer is only for streams opted in to
// 'showErrorsAsEvents': for any other stream the enriched events must leave the identity slot
// empty (the caller-opted-in contract of recordActiveEventIdentity).
TEST_F(ChangeStreamBatchedEnrichmentStageTest, NoIdentityRecordedWhenNotOptedIn) {
    auto source = MockStage::createForTest(std::vector<Document>{csEvent(1), csEvent(2)}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());

    ASSERT_TRUE(stage->getNext().isAdvanced());
    ASSERT_FALSE(_expCtx->getActiveChangeStreamEvent().has_value());
    ASSERT_FALSE(_expCtx->getActiveChangeStreamErrorSource().has_value());

    ASSERT_TRUE(stage->getNext().isAdvanced());
    ASSERT_FALSE(_expCtx->getActiveChangeStreamEvent().has_value());
    ASSERT_FALSE(_expCtx->getActiveChangeStreamErrorSource().has_value());
}

TEST_F(ChangeStreamBatchedEnrichmentStageTest, ReRecordsEventIdentityWhenBufferedEventIsEmitted) {
    // The stage holds events back while enriching the batch; the stages above never saw them when
    // they were pulled. Each released event must carry its identity in the active-event slot, so
    // a failure on it converts with its own resume token.
    enableErrorEvents();

    auto source = MockStage::createForTest(std::vector<Document>{csEvent(1), csEvent(2)}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());

    ASSERT_TRUE(stage->getNext().isAdvanced());
    // The boundary clears the identity after every successful result; simulate that, then release
    // the buffered event.
    topClearsAfterDelivery();

    auto second = stage->getNext();
    ASSERT_TRUE(second.isAdvanced());
    const auto& identity = _expCtx->getActiveChangeStreamEvent();
    ASSERT_TRUE(identity) << "the released event's identity must be recorded";
    ASSERT_VALUE_EQ((*identity)["_id"], Value(Document{{"_id", 2}}));
}

// A deferred enrichment failure on the last event before EOF: after the failure surfaces, the
// buffered EOF must still surface (the stage used to switch to kBuffer with the EOF still buffered,
// tripping tassert 12916805 on the next getNext()).
TEST_F(ChangeStreamBatchedEnrichmentStageTest,
       DeferredFailureOnLastEventBeforeEOFStillSurfacesEOF) {
    enableErrorEvents();
    auto source = MockStage::createForTest(std::vector<Document>{csEvent(1)}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());
    stage->enrichFn = [](Document) -> boost::optional<Document> {
        uasserted(ErrorCodes::BadValue, "simulated lookup failure");
    };

    // The deferred failure surfaces for event 1 (the top converts it into an error event).
    ASSERT_THROWS_CODE(stage->getNext(), AssertionException, ErrorCodes::BadValue);
    topClearsAfterDelivery();

    // The stream must continue: the buffered EOF surfaces next.
    ASSERT_TRUE(stage->getNext().isEOF());
}

// Same, with an enriched prefix ahead of the failing event.
TEST_F(ChangeStreamBatchedEnrichmentStageTest, DeferredFailureAfterEnrichedPrefixStillSurfacesEOF) {
    enableErrorEvents();
    auto source = MockStage::createForTest(std::vector<Document>{csEvent(1), csEvent(2)}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());
    stage->enrichFn = [](Document d) -> boost::optional<Document> {
        uassert(ErrorCodes::BadValue,
                "simulated lookup failure",
                d["_id"].getDocument()["_id"].getInt() != 2);
        return d;
    };

    ASSERT_TRUE(stage->getNext().isAdvanced());
    topClearsAfterDelivery();
    ASSERT_THROWS_CODE(stage->getNext(), AssertionException, ErrorCodes::BadValue);
    topClearsAfterDelivery();
    ASSERT_TRUE(stage->getNext().isEOF());
}

// A convertible failure raised BELOW the enrichment stage while an earlier event is buffered must
// surface after the buffered event (stream order), attributed to the failing event, rather than
// escaping fillBatch() ahead of it and stranding the buffered event.
TEST_F(ChangeStreamBatchedEnrichmentStageTest,
       ConvertibleFailureBelowIsDeferredBehindBufferedEvents) {
    enableErrorEvents();
    auto expCtx = _expCtx;
    auto source =
        make_intrusive<ThrowingSourceStage>(_expCtx, std::vector<Document>{csEvent(1)}, [expCtx] {
            // The transform recorded event 2 before a stage below the enrichment stage (e.g. the
            // pre-image lookup, or a user $match swapped below updateLookup) failed on it.
            change_stream::recordActiveEventIdentity(expCtx, csEvent(2));
            uasserted(ErrorCodes::BadValue, "simulated failure below the enrichment stage");
        });
    auto stage = make_intrusive<ChangeStreamEnrichmentStageMock>(_expCtx, looseLimits());
    MockStage::setSource_forTest(stage, source.get());

    // Stream order: event 1 must be delivered before the failure of event 2.
    auto first = stage->getNext();
    ASSERT_TRUE(first.isAdvanced()) << "event 1 must be delivered before event 2's failure";
    ASSERT_EQ(first.getDocument()["_id"].getDocument()["_id"].getInt(), 1);
    topClearsAfterDelivery();

    // Then event 2's failure, attributed to event 2.
    ASSERT_THROWS_CODE(stage->getNext(), AssertionException, ErrorCodes::BadValue);
    const auto& identity = _expCtx->getActiveChangeStreamEvent();
    ASSERT_TRUE(identity);
    ASSERT_VALUE_EQ((*identity)["_id"], Value(Document{{"_id", 2}}));
}

// A missing required pre-image below the enrichment stage is deferred like any convertible
// failure, but must surface with no identity, so the top fails the stream closed.
TEST_F(ChangeStreamBatchedEnrichmentStageTest, DeferredRequiredImageMissingFailsClosed) {
    enableErrorEvents();
    auto expCtx = _expCtx;
    auto source =
        make_intrusive<ThrowingSourceStage>(_expCtx, std::vector<Document>{csEvent(1)}, [expCtx] {
            change_stream::recordActiveEventIdentity(expCtx, csEvent(2));
            // What ChangeStreamAddPreImageStage does for a missing 'required' pre-image.
            try {
                uasserted(ErrorCodes::NoMatchingDocument, "required pre-image missing");
            } catch (const DBException& ex) {
                change_stream::classifyLookupFailure(expCtx, ex, true /* isRequiredImageMissing */);
                throw;
            }
        });
    auto stage = make_intrusive<ChangeStreamEnrichmentStageMock>(_expCtx, looseLimits());
    MockStage::setSource_forTest(stage, source.get());

    auto first = stage->getNext();
    ASSERT_TRUE(first.isAdvanced()) << "event 1 must be delivered before event 2's failure";
    ASSERT_EQ(first.getDocument()["_id"].getDocument()["_id"].getInt(), 1);
    topClearsAfterDelivery();

    try {
        stage->getNext();
        FAIL("expected NoMatchingDocument");
    } catch (const DBException& ex) {
        ASSERT_EQ(ex.code(), ErrorCodes::NoMatchingDocument);
        ASSERT_FALSE(_expCtx->getActiveChangeStreamEvent())
            << "a missing required image must not be attributed to an event (fail closed)";
        ASSERT_FALSE(change_stream::tryBuildErrorEvent(ex, _expCtx));
    }
}

// A transient lookup failure is not deferred for conversion: it propagates right away, as with
// showErrorsAsEvents off, so that a resume delivers the event.
TEST_F(ChangeStreamBatchedEnrichmentStageTest, TransientLookupFailureIsNotDeferred) {
    enableErrorEvents();
    auto source = MockStage::createForTest(std::vector<Document>{csEvent(1), csEvent(2)}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());
    auto expCtx = _expCtx;
    stage->enrichFn = [expCtx](Document d) -> boost::optional<Document> {
        if (d["_id"].getDocument()["_id"].getInt() == 2) {
            expCtx->setActiveChangeStreamErrorSource(ChangeStreamErrorSource::kInternalPipeline);
            uasserted(ErrorCodes::WriteConflict, "simulated transient lookup failure");
        }
        return d;
    };

    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::WriteConflict);
    // Nothing was deferred: event 1 was not emitted ahead of the failure, and the stage did not
    // hold the failure back to surface later.
    ASSERT_EQ(stage->enrichCalls, 2);
}

// The internal-pipeline source set by the lookup must survive while the enriched prefix is
// delivered, so the deferred failure is still labelled internal-pipeline.
TEST_F(ChangeStreamBatchedEnrichmentStageTest, DeferredFailureKeepsItsErrorSource) {
    enableErrorEvents();
    auto source = MockStage::createForTest(
        std::vector<Document>{csEvent(1), csEvent(2), csEvent(3)}, _expCtx);
    auto stage = makeStage(std::move(source), looseLimits());
    auto expCtx = _expCtx;
    stage->enrichFn = [expCtx](Document d) -> boost::optional<Document> {
        if (d["_id"].getDocument()["_id"].getInt() == 2) {
            // What ChangeStreamUpdateLookupStage does before rethrowing a lookup failure.
            expCtx->setActiveChangeStreamErrorSource(ChangeStreamErrorSource::kInternalPipeline);
            uasserted(ErrorCodes::BadValue, "simulated lookup failure");
        }
        return d;
    };

    ASSERT_TRUE(stage->getNext().isAdvanced());  // event 1
    topClearsAfterDelivery();

    ASSERT_THROWS_CODE(stage->getNext(), AssertionException, ErrorCodes::BadValue);  // event 2
    const auto& source2 = _expCtx->getActiveChangeStreamErrorSource();
    ASSERT_TRUE(source2.has_value()) << "the deferred lookup failure lost its source label";
    ASSERT_EQ(*source2, ChangeStreamErrorSource::kInternalPipeline);
}

}  // namespace
}  // namespace mongo::exec::agg
