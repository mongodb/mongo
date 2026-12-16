// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/exec/agg/change_stream_check_resumability_stage.h"
#include "mongo/db/exec/agg/change_stream_convert_errors_stage.h"
#include "mongo/db/exec/agg/change_stream_ensure_resume_token_present_stage.h"
#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/exec/agg/high_water_mark_provider.h"
#include "mongo/db/exec/agg/mock_stage.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/document_value_test_util.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/document_source_change_stream_check_resumability.h"
#include "mongo/db/pipeline/document_source_change_stream_ensure_resume_token_present.h"
#include "mongo/db/pipeline/document_source_change_stream_gen.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/pipeline/process_interface/stub_mongo_process_interface.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/log_capture.h"
#include "mongo/unittest/log_test.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/intrusive_counter.h"
#include "mongo/util/uuid.h"

#include <deque>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

using boost::intrusive_ptr;

namespace mongo {
namespace {
using namespace std::literals::string_view_literals;

// The base fixture for the CheckResumability error-as-events tests: an aggregation context plus a
// stable test uuid.
class CheckResumabilityErrorAsEventsTest : public AggregationContextFixture {
protected:
    static const UUID& testUuid() {
        static const UUID* uuid = new UUID(UUID::gen());
        return *uuid;
    }
};

// A source which returns queued results, or throws the queued status, in order. Used to simulate
// errors raised by the oplog scan.
class ThrowingSourceStage : public exec::agg::Stage {
public:
    explicit ThrowingSourceStage(const boost::intrusive_ptr<ExpressionContext>& expCtx)
        : exec::agg::Stage("$throwingSource"sv, expCtx) {}

    void push_back(exec::agg::GetNextResult result) {
        _queue.push_back({std::move(result)});
    }

    // Queues 'status' to be thrown. A given 'identity' is recorded on the ExpressionContext for
    // that pull only, as the stage which failed on the event would record it.
    void pushError(Status status, boost::optional<Document> identity = boost::none) {
        _queue.push_back({std::move(status), std::move(identity)});
    }

protected:
    exec::agg::GetNextResult doGetNext() override {
        if (_queue.empty()) {
            return exec::agg::GetNextResult::makeEOF();
        }
        auto next = std::move(_queue.front());
        _queue.pop_front();
        if (next.identity) {
            pExpCtx->setActiveChangeStreamEvent(*next.identity);
        }
        if (auto* status = std::get_if<Status>(&next.result)) {
            uassertStatusOK(*status);
        }
        return std::get<exec::agg::GetNextResult>(std::move(next.result));
    }

private:
    struct Entry {
        std::variant<exec::agg::GetNextResult, Status> result;
        boost::optional<Document> identity;
    };
    std::deque<Entry> _queue;
};

class CheckResumabilityTranslationTest : public CheckResumabilityErrorAsEventsTest {
protected:
    static constexpr std::string_view kCappedPositionLostMsg = "oplog rolled over"sv;

    void setShowErrorsAsEvents(bool showErrorsAsEvents) {
        DocumentSourceChangeStreamSpec spec;
        spec.setShowErrorsAsEvents(showErrorsAsEvents);
        getExpCtx()->setChangeStreamSpec(spec);
    }

    // Marks the stream as rebuilt for an end-of-transaction lookback which scans from
    // 'backfillingStart', preserving any option already set on the context's change stream spec.
    void setBackfillingStartAtOperationTime(Timestamp backfillingStart) {
        auto spec = getExpCtx()->getChangeStreamSpec().value_or(DocumentSourceChangeStreamSpec());
        spec.setBackfillingStartAtOperationTime(backfillingStart);
        getExpCtx()->setChangeStreamSpec(spec);
    }

    // Returns the message of the exception thrown by the stage's next getNext().
    std::string getErrorMessage(
        const intrusive_ptr<exec::agg::ChangeStreamCheckResumabilityStage>& stage) {
        try {
            stage->getNext();
        } catch (const DBException& ex) {
            return ex.what();
        }
        FAIL("Expected the stage to throw");
        MONGO_UNREACHABLE;
    }

    ResumeTokenData makeToken(std::string_view id, int version = 0) const {
        return {Timestamp(100, 1), version, 0, testUuid(), Value(Document{{"_id"sv, id}})};
    }

    Document makeEvent(std::string_view id) const {
        MutableDocument doc;
        const auto tokenDoc = ResumeToken(makeToken(id)).toDocument();
        doc.setField("_id"sv, Value(tokenDoc));
        doc.metadata().setSortKey(Value(tokenDoc), true);
        return doc.freeze();
    }

    // An operationType:"error" event with the token for 'id' as _id and sort key, or without a
    // sort key.
    Document makeErrorEvent(std::string_view id, bool withSortKey = true, int version = 0) const {
        MutableDocument doc;
        const auto tokenDoc = ResumeToken(makeToken(id, version)).toDocument();
        doc.setField("_id"sv, Value(tokenDoc));
        doc.setField("operationType"sv, Value("error"sv));
        doc.setField("error"sv, Value(Document{{"source"sv, "user-pipeline"sv}}));
        if (withSortKey) {
            doc.metadata().setSortKey(Value(tokenDoc), true);
        }
        return doc.freeze();
    }

    // Builds a stage resuming from the token with _id "2", fed by a source which has the queued
    // results given by 'setUpSource'.
    intrusive_ptr<exec::agg::ChangeStreamCheckResumabilityStage> makeStage() {
        auto token = makeToken("2");
        DocumentSourceChangeStreamSpec spec;
        spec.setStartAfter(ResumeToken(token));
        auto ds = DocumentSourceChangeStreamCheckResumability::create(getExpCtx(), spec);
        auto stage = boost::dynamic_pointer_cast<exec::agg::ChangeStreamCheckResumabilityStage>(
            exec::agg::buildStage(ds));
        _source = make_intrusive<ThrowingSourceStage>(getExpCtx());
        exec::agg::MockStage::setSource_forTest(stage, _source.get());
        return stage;
    }

    void assertErrorCode(ErrorCodes::Error expected,
                         intrusive_ptr<exec::agg::ChangeStreamCheckResumabilityStage> stage) {
        try {
            stage->getNext();
            FAIL("Expected the stage to throw");
        } catch (const DBException& ex) {
            ASSERT_EQ(ex.code(), expected);
        }
    }

    intrusive_ptr<ThrowingSourceStage> _source;
};

TEST_F(CheckResumabilityTranslationTest, TranslationCappedPositionLostBeforeResumePointOptedIn) {
    setShowErrorsAsEvents(true);
    auto stage = makeStage();
    _source->push_back(makeEvent("1"));
    _source->pushError({ErrorCodes::CappedPositionLost, kCappedPositionLostMsg});
    assertErrorCode(ErrorCodes::RetryChangeStream, stage);
}

TEST_F(CheckResumabilityTranslationTest, TranslationCappedPositionLostAfterResumePointOptedIn) {
    setShowErrorsAsEvents(true);
    auto stage = makeStage();
    _source->push_back(makeEvent("3"));
    _source->pushError({ErrorCodes::CappedPositionLost, kCappedPositionLostMsg});
    ASSERT_TRUE(stage->getNext().isAdvanced());
    assertErrorCode(ErrorCodes::RetryChangeStream, stage);
}

TEST_F(CheckResumabilityTranslationTest, TranslationCappedPositionLostAfterResumePointNotOptedIn) {
    setShowErrorsAsEvents(false);
    auto stage = makeStage();
    _source->push_back(makeEvent("3"));
    _source->pushError({ErrorCodes::CappedPositionLost, kCappedPositionLostMsg});
    ASSERT_TRUE(stage->getNext().isAdvanced());
    assertErrorCode(ErrorCodes::CappedPositionLost, stage);
}

TEST_F(CheckResumabilityTranslationTest, TranslationMinTsMissingBeforeResumePoint) {
    for (bool optedIn : {true, false}) {
        setShowErrorsAsEvents(optedIn);
        auto stage = makeStage();
        _source->pushError({ErrorCodes::OplogQueryMinTsMissing, "fell off"});
        assertErrorCode(ErrorCodes::ChangeStreamHistoryLost, stage);
    }
}

TEST_F(CheckResumabilityTranslationTest, TranslationMinTsMissingOrdinaryResumeReportsResumePoint) {
    setShowErrorsAsEvents(true);
    auto stage = makeStage();
    _source->pushError({ErrorCodes::OplogQueryMinTsMissing, "fell off"});

    const auto message = getErrorMessage(stage);
    const auto t0 = makeToken("2").clusterTime.toString();
    ASSERT_NE(std::string::npos, message.find("scanStartTimestamp: " + t0));
    ASSERT_NE(std::string::npos, message.find("resumeTimestamp: " + t0));
    ASSERT_NE(std::string::npos, message.find("lookback: false"));
}

TEST_F(CheckResumabilityTranslationTest, TranslationMinTsMissingLookbackReportsFloor) {
    setShowErrorsAsEvents(true);
    const Timestamp lookbackFloor{50, 1};
    setBackfillingStartAtOperationTime(lookbackFloor);
    auto stage = makeStage();
    _source->pushError({ErrorCodes::OplogQueryMinTsMissing, "fell off"});

    const auto message = getErrorMessage(stage);
    // The message names the lookback floor as the scan start, which is the timestamp that rolled
    // off, while still reporting the resume point and that the scan was a lookback.
    ASSERT_NE(std::string::npos, message.find("scanStartTimestamp: " + lookbackFloor.toString()));
    ASSERT_NE(std::string::npos,
              message.find("resumeTimestamp: " + makeToken("2").clusterTime.toString()));
    ASSERT_NE(std::string::npos, message.find("lookback: true"));
}

TEST_F(CheckResumabilityTranslationTest, TranslationMinTsMissingAfterResumePointPropagates) {
    for (bool optedIn : {true, false}) {
        setShowErrorsAsEvents(optedIn);
        auto stage = makeStage();
        _source->push_back(makeEvent("3"));
        _source->pushError({ErrorCodes::OplogQueryMinTsMissing, "fell off"});
        ASSERT_TRUE(stage->getNext().isAdvanced());
        assertErrorCode(ErrorCodes::OplogQueryMinTsMissing, stage);
    }
}

TEST_F(CheckResumabilityTranslationTest, TranslationLeavesOtherErrorsUnchanged) {
    setShowErrorsAsEvents(true);
    auto stage = makeStage();
    _source->pushError({ErrorCodes::InternalError, "other"});
    assertErrorCode(ErrorCodes::InternalError, stage);
}

/**
 * A process interface which reports that the node is a shard with the given id.
 */
class ShardIdProcessInterface final : public StubMongoProcessInterface {
public:
    explicit ShardIdProcessInterface(boost::optional<ShardId> shardId)
        : _shardId(std::move(shardId)) {}

    boost::optional<ShardId> getShardId(OperationContext*) const override {
        return _shardId;
    }

private:
    boost::optional<ShardId> _shardId;
};

class CheckResumabilityGapBuildTest : public CheckResumabilityTranslationTest {
protected:
    void setUp() override {
        CheckResumabilityTranslationTest::setUp();
        setShowErrorsAsEvents(true);
        getExpCtx()->setChangeStreamOplogFloorAfterRollover(kFloor);
        setShardId(boost::none);
    }

    void setShardId(boost::optional<ShardId> shardId) {
        getExpCtx()->setMongoProcessInterface(
            std::make_shared<ShardIdProcessInterface>(std::move(shardId)));
    }

    // Returns the code of the exception thrown by the stage's next getNext().
    ErrorCodes::Error getSignalCode(
        const intrusive_ptr<exec::agg::ChangeStreamCheckResumabilityStage>& stage) {
        try {
            stage->getNext();
        } catch (const DBException& ex) {
            return ex.code();
        }
        FAIL("Expected the stage to throw");
        MONGO_UNREACHABLE;
    }

    static inline const Timestamp kFloor{200, 1};
};

TEST_F(CheckResumabilityGapBuildTest, GapBuildLogsDebugMessage) {
    getExpCtx()->setChangeStreamOplogFloorAfterRollover(kFloor);
    unittest::MinimumLoggedSeverityGuard severityGuard{logv2::LogComponent::kQuery,
                                                       logv2::LogSeverity::Debug(3)};
    auto stage = makeStage();
    _source->push_back(makeEvent("3"));

    unittest::LogCaptureGuard logs;
    ASSERT_EQ(getSignalCode(stage), ErrorCodes::ChangeStreamHistoryLost);
    logs.stop();
    ASSERT_EQ(logs.countBSONContainingSubset(BSON("id" << 13732401)), 1);
}

TEST_F(CheckResumabilityGapBuildTest, GapBuildStashesGapAndSignals) {
    auto stage = makeStage();
    _source->push_back(makeEvent("1"));
    _source->push_back(makeEvent("3"));

    ASSERT_EQ(getSignalCode(stage), ErrorCodes::ChangeStreamHistoryLost);

    const auto& gap = getExpCtx()->getPendingChangeStreamResumeGap();
    ASSERT_TRUE(gap.has_value());
    ASSERT_DOCUMENT_EQ((*gap)["_id"].getDocument(), ResumeToken(makeToken("2")).toDocument());
    ASSERT_EQ((*gap)["operationType"].getStringData(), "error"sv);
    ASSERT_EQ((*gap)["clusterTime"].getTimestamp(), makeToken("2").clusterTime);
    const auto error = (*gap)["error"].getDocument();
    ASSERT_EQ(error["source"].getStringData(), "resume-gap"sv);
    ASSERT_EQ(error["code"].getInt(), ErrorCodes::ChangeStreamHistoryLost);
    ASSERT_EQ(error["earliestOplogTimestamp"].getTimestamp(), kFloor);
    // An ordinary resume scans from the resume point and is not a lookback.
    ASSERT_EQ(error["scanStartTimestamp"].getTimestamp(), makeToken("2").clusterTime);
    ASSERT_FALSE(error["lookback"].getBool());
    ASSERT_EQ(error["skippedClusterTimeRange"]["from"].getTimestamp(), makeToken("2").clusterTime);
    ASSERT_EQ(error["skippedClusterTimeRange"]["to"].getTimestamp(), kFloor);
    ASSERT_TRUE(error["shardId"].missing());
    // The router-side retargeting trusts this metadata over the body fields, which user reshaping
    // stages could forge.
    ASSERT_TRUE(gap->metadata().hasChangeStreamResumeGapTimestamp());
    ASSERT_EQ(gap->metadata().getChangeStreamResumeGapTimestamp(), kFloor);
}

TEST_F(CheckResumabilityGapBuildTest, GapBuildClampsBoundaryAtResumePoint) {
    // A lookback scan's start can roll off while the resume point survives: the floor then sits
    // before the resume token. Retargeting at it would replay events the client already saw, so
    // the retargeting boundary and the reported skipped range are clamped at the resume point,
    // while 'earliestOplogTimestamp' still reports the earliest surviving entry.
    const Timestamp kEarlyFloor{50, 1};
    ASSERT_LT(kEarlyFloor, makeToken("2").clusterTime);
    getExpCtx()->setChangeStreamOplogFloorAfterRollover(kEarlyFloor);

    auto stage = makeStage();
    _source->push_back(makeEvent("1"));
    _source->push_back(makeEvent("3"));

    ASSERT_EQ(getSignalCode(stage), ErrorCodes::ChangeStreamHistoryLost);

    const auto& gap = getExpCtx()->getPendingChangeStreamResumeGap();
    ASSERT_TRUE(gap.has_value());
    const auto error = (*gap)["error"].getDocument();
    ASSERT_EQ(error["earliestOplogTimestamp"].getTimestamp(), kEarlyFloor);
    ASSERT_EQ(error["skippedClusterTimeRange"]["from"].getTimestamp(), makeToken("2").clusterTime);
    ASSERT_EQ(error["skippedClusterTimeRange"]["to"].getTimestamp(), makeToken("2").clusterTime);
    ASSERT_TRUE(gap->metadata().hasChangeStreamResumeGapTimestamp());
    ASSERT_EQ(gap->metadata().getChangeStreamResumeGapTimestamp(), makeToken("2").clusterTime);
}

TEST_F(CheckResumabilityGapBuildTest, GapBuildStashesLookbackFields) {
    const Timestamp lookbackFloor{50, 1};
    getExpCtx()->setChangeStreamOplogFloorAfterRollover(kFloor);
    setBackfillingStartAtOperationTime(lookbackFloor);
    auto stage = makeStage();
    _source->push_back(makeEvent("1"));
    _source->push_back(makeEvent("3"));

    ASSERT_EQ(getSignalCode(stage), ErrorCodes::ChangeStreamHistoryLost);

    const auto& gap = getExpCtx()->getPendingChangeStreamResumeGap();
    ASSERT_TRUE(gap.has_value());
    const auto error = (*gap)["error"].getDocument();
    // A lookback scan starts at the floor, which is the timestamp that actually rolled off.
    ASSERT_EQ(error["scanStartTimestamp"].getTimestamp(), lookbackFloor);
    ASSERT_TRUE(error["lookback"].getBool());
    ASSERT_EQ(error["earliestOplogTimestamp"].getTimestamp(), kFloor);
    ASSERT_EQ(error["skippedClusterTimeRange"]["from"].getTimestamp(), makeToken("2").clusterTime);
}

TEST_F(CheckResumabilityGapBuildTest, GapBuildOneGapPerStream) {
    auto stage = makeStage();
    _source->push_back(makeEvent("3"));
    _source->push_back(makeEvent("4"));

    ASSERT_EQ(getSignalCode(stage), ErrorCodes::ChangeStreamHistoryLost);
    getExpCtx()->releasePendingChangeStreamResumeGap();

    // The stage is now on its surpassed fast path and never builds a second gap.
    auto result = stage->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_FALSE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());
}

TEST_F(CheckResumabilityGapBuildTest, GapBuildShardIdOnShard) {
    setShardId(ShardId("shardA"));
    auto stage = makeStage();
    _source->push_back(makeEvent("3"));

    ASSERT_EQ(getSignalCode(stage), ErrorCodes::ChangeStreamHistoryLost);
    const auto& gap = getExpCtx()->getPendingChangeStreamResumeGap();
    ASSERT_TRUE(gap.has_value());
    ASSERT_EQ((*gap)["error"]["shardId"].getStringData(), "shardA"sv);
}

TEST_F(CheckResumabilityGapBuildTest, GapBuildNotWhenTokenFound) {
    auto stage = makeStage();
    _source->push_back(makeEvent("2"));
    _source->push_back(makeEvent("3"));

    ASSERT_TRUE(stage->getNext().isAdvanced());
    ASSERT_TRUE(stage->getNext().isAdvanced());
    ASSERT_FALSE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());
}

TEST_F(CheckResumabilityGapBuildTest, GapBuildNotWithoutFloorOrOptIn) {
    {
        // Opted in, but a fresh context has no floor.
        auto expCtx = make_intrusive<ExpressionContextForTest>();
        DocumentSourceChangeStreamSpec spec;
        spec.setShowErrorsAsEvents(true);
        spec.setStartAfter(ResumeToken(makeToken("2")));
        expCtx->setChangeStreamSpec(spec);
        expCtx->setMongoProcessInterface(std::make_shared<ShardIdProcessInterface>(boost::none));
        auto ds = DocumentSourceChangeStreamCheckResumability::create(expCtx, spec);
        auto stage = boost::dynamic_pointer_cast<exec::agg::ChangeStreamCheckResumabilityStage>(
            exec::agg::buildStage(ds));
        auto source = make_intrusive<ThrowingSourceStage>(expCtx);
        source->push_back(makeEvent("3"));
        exec::agg::MockStage::setSource_forTest(stage, source.get());
        ASSERT_TRUE(stage->getNext().isAdvanced());
        ASSERT_FALSE(expCtx->getPendingChangeStreamResumeGap().has_value());
    }
    {
        setShowErrorsAsEvents(false);
        auto stage = makeStage();
        _source->push_back(makeEvent("3"));
        ASSERT_TRUE(stage->getNext().isAdvanced());
        ASSERT_FALSE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());
    }
}

TEST_F(CheckResumabilityGapBuildTest, GapBuildConvertErrorsStageDeliversGapWithoutError) {
    auto stage = makeStage();
    _source->push_back(makeEvent("3"));

    auto converter = make_intrusive<exec::agg::ChangeStreamConvertErrorsStage>(
        "$_internalChangeStreamConvertErrors"sv, getExpCtx());
    exec::agg::MockStage::setSource_forTest(converter, stage.get());

    auto result = converter->getNext();
    ASSERT_TRUE(result.isAdvanced());
    const auto doc = result.getDocument();
    ASSERT_EQ(doc["operationType"].getStringData(), "error"sv);
    ASSERT_EQ(doc["error"]["source"].getStringData(), "resume-gap"sv);
    ASSERT_DOCUMENT_EQ(doc["_id"].getDocument(), ResumeToken(makeToken("2")).toDocument());
}

TEST_F(CheckResumabilityGapBuildTest, GapEofBuildsGapAtEndOfStream) {
    auto stage = makeStage();
    _source->push_back(makeEvent("1"));

    ASSERT_EQ(getSignalCode(stage), ErrorCodes::ChangeStreamHistoryLost);
    const auto& gap = getExpCtx()->getPendingChangeStreamResumeGap();
    ASSERT_TRUE(gap.has_value());
    ASSERT_DOCUMENT_EQ((*gap)["_id"].getDocument(), ResumeToken(makeToken("2")).toDocument());
    ASSERT_EQ((*gap)["error"]["earliestOplogTimestamp"].getTimestamp(), kFloor);
    getExpCtx()->releasePendingChangeStreamResumeGap();

    // Nothing was displaced, and the gap is reported only once.
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_FALSE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());
}

TEST_F(CheckResumabilityGapBuildTest, GapEofPauseDoesNotBuildGap) {
    getExpCtx()->setChangeStreamOplogFloorAfterRollover(kFloor);
    auto stage = makeStage();
    _source->push_back(exec::agg::GetNextResult::makePauseExecution());

    ASSERT_TRUE(stage->getNext().isPaused());
    ASSERT_FALSE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());

    // The gap is built once the stream really ends.
    ASSERT_EQ(getSignalCode(stage), ErrorCodes::ChangeStreamHistoryLost);
}

TEST_F(CheckResumabilityGapBuildTest, GapEofNotWhenTokenFound) {
    auto stage = makeStage();
    _source->push_back(makeEvent("2"));

    ASSERT_TRUE(stage->getNext().isAdvanced());
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_FALSE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());
}

TEST_F(CheckResumabilityGapBuildTest, GapEofNotWithoutFloor) {
    auto expCtx = make_intrusive<ExpressionContextForTest>();
    DocumentSourceChangeStreamSpec spec;
    spec.setShowErrorsAsEvents(true);
    spec.setStartAfter(ResumeToken(makeToken("2")));
    expCtx->setChangeStreamSpec(spec);
    expCtx->setMongoProcessInterface(std::make_shared<ShardIdProcessInterface>(boost::none));
    auto ds = DocumentSourceChangeStreamCheckResumability::create(expCtx, spec);
    auto stage = boost::dynamic_pointer_cast<exec::agg::ChangeStreamCheckResumabilityStage>(
        exec::agg::buildStage(ds));
    auto source = make_intrusive<ThrowingSourceStage>(expCtx);
    exec::agg::MockStage::setSource_forTest(stage, source.get());

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_FALSE(expCtx->getPendingChangeStreamResumeGap().has_value());
}

TEST_F(CheckResumabilityGapBuildTest, GapEofNotWhenNotOptedIn) {
    setShowErrorsAsEvents(false);
    auto stage = makeStage();

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_FALSE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());
}

/**
 * A stage which fails with a convertible error for every event it pulls from its source,
 * modelling a failing user stage above the detector.
 */
class FailOnEventStage final : public exec::agg::Stage {
public:
    explicit FailOnEventStage(const boost::intrusive_ptr<ExpressionContext>& expCtx)
        : exec::agg::Stage("$failOnEvent"sv, expCtx) {}

protected:
    exec::agg::GetNextResult doGetNext() final {
        auto result = pSource->getNext();
        if (result.isAdvanced()) {
            uasserted(ErrorCodes::TypeMismatch, "stage failure");
        }
        return result;
    }
};

TEST_F(CheckResumabilityGapBuildTest, HeldInputIsNextResultAfterGap) {
    getExpCtx()->setChangeStreamOplogFloorAfterRollover(kFloor);
    auto stage = makeStage();
    _source->push_back(makeEvent("1"));
    _source->push_back(makeEvent("3"));
    _source->push_back(makeEvent("4"));

    ASSERT_EQ(getSignalCode(stage), ErrorCodes::ChangeStreamHistoryLost);
    getExpCtx()->releasePendingChangeStreamResumeGap();

    auto result = stage->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_DOCUMENT_EQ(result.getDocument()["_id"].getDocument(),
                       ResumeToken(makeToken("3")).toDocument());
    // The identity is recorded again for stages above.
    ASSERT_TRUE(getExpCtx()->getActiveChangeStreamEvent().has_value());
    ASSERT_DOCUMENT_EQ((*getExpCtx()->getActiveChangeStreamEvent())["_id"].getDocument(),
                       ResumeToken(makeToken("3")).toDocument());

    // Then the stage continues with the rest of its input.
    result = stage->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_DOCUMENT_EQ(result.getDocument()["_id"].getDocument(),
                       ResumeToken(makeToken("4")).toDocument());
    ASSERT_TRUE(stage->getNext().isEOF());
}

TEST_F(CheckResumabilityGapBuildTest, HeldInputPullsNothingFromSourceBeforeDelivery) {
    getExpCtx()->setChangeStreamOplogFloorAfterRollover(kFloor);
    auto stage = makeStage();
    _source->push_back(makeEvent("3"));
    // If the source were consulted before the held input, this error would surface instead.
    _source->pushError({ErrorCodes::InternalError, "must not be pulled"});

    ASSERT_EQ(getSignalCode(stage), ErrorCodes::ChangeStreamHistoryLost);
    getExpCtx()->releasePendingChangeStreamResumeGap();

    ASSERT_TRUE(stage->getNext().isAdvanced());
}

TEST_F(CheckResumabilityGapBuildTest, HeldInputFailureAboveIsAttributedToHeldEvent) {
    getExpCtx()->setChangeStreamOplogFloorAfterRollover(kFloor);
    auto stage = makeStage();
    _source->push_back(makeEvent("3"));

    auto failing = make_intrusive<FailOnEventStage>(getExpCtx());
    exec::agg::MockStage::setSource_forTest(failing, stage.get());
    auto converter = make_intrusive<exec::agg::ChangeStreamConvertErrorsStage>(
        "$_internalChangeStreamConvertErrors"sv, getExpCtx());
    exec::agg::MockStage::setSource_forTest(converter, failing.get());

    // The gap is delivered first.
    auto result = converter->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_EQ(result.getDocument()["error"]["source"].getStringData(), "resume-gap"sv);

    // The held event is not skipped; the stage above fails on it and the error event carries its
    // token.
    result = converter->getNext();
    ASSERT_TRUE(result.isAdvanced());
    const auto doc = result.getDocument();
    ASSERT_EQ(doc["operationType"].getStringData(), "error"sv);
    ASSERT_EQ(doc["error"]["code"].getInt(), static_cast<int>(ErrorCodes::TypeMismatch));
    ASSERT_DOCUMENT_EQ(doc["_id"].getDocument(), ResumeToken(makeToken("3")).toDocument());
}

class CheckResumabilityErrorEventPositionTest : public CheckResumabilityGapBuildTest {
protected:
    static bool isErrorEventResult(const exec::agg::GetNextResult& result) {
        return result.isAdvanced() &&
            result.getDocument()["operationType"].getType() == BSONType::string &&
            result.getDocument()["operationType"].getStringData() == "error"sv;
    }

    Document makeGapForToken() const {
        const Value token(ResumeToken(makeToken("2")).toDocument());
        MutableDocument gap;
        gap.setField("operationType"sv, Value("error"sv));
        gap.setField("_id"sv, token);
        gap.setField("error"sv, Value(Document{{"source"sv, "resume-gap"sv}}));
        gap.metadata().setSortKey(token, true);
        return gap.freeze();
    }
};

TEST_F(CheckResumabilityErrorEventPositionTest, ErrorEventPositionGapForTokenIsForwarded) {
    auto stage = makeStage();
    // One gap per shard; none is deduplicated.
    _source->push_back(makeGapForToken());
    _source->push_back(makeGapForToken());
    _source->push_back(makeEvent("3"));

    for (int i = 0; i < 2; ++i) {
        auto result = stage->getNext();
        ASSERT_TRUE(result.isAdvanced());
        ASSERT_EQ(result.getDocument()["error"]["source"].getStringData(), "resume-gap"sv);
    }
    // The gap's sort key is the client's token, so forwarding it must also advance the resume
    // status to kFoundToken (the router's ensure-resume-token-present stage relies on this).
    ASSERT_EQ(stage->getResumeStatusForTest(),
              exec::agg::ChangeStreamCheckResumabilityStage::ResumeStatus::kFoundToken);
    // The resume point is accounted for, so no gap is built for the next event.
    auto result = stage->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_FALSE(isErrorEventResult(result));
    ASSERT_FALSE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());
}

TEST_F(CheckResumabilityErrorEventPositionTest, ErrorEventPositionWithoutSortKeyIsForwarded) {
    getExpCtx()->setChangeStreamOplogFloorAfterRollover(kFloor);
    auto stage = makeStage();
    _source->push_back(makeErrorEvent("1", false /* withSortKey */));
    _source->push_back(makeEvent("3"));

    auto result = stage->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_FALSE(result.getDocument().metadata().hasSortKey());
    ASSERT_EQ(result.getDocument()["operationType"].getStringData(), "error"sv);

    // The resume state is unchanged: the next event still surpasses the token without it having
    // been found or accounted for, so the gap is built.
    ASSERT_EQ(getSignalCode(stage), ErrorCodes::ChangeStreamHistoryLost);
}

TEST_F(CheckResumabilityErrorEventPositionTest, ErrorEventPositionBeforeTokenIsSwallowed) {
    auto stage = makeStage();
    _source->push_back(makeErrorEvent("1"));
    _source->push_back(makeEvent("2"));

    auto result = stage->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_FALSE(isErrorEventResult(result));
    ASSERT_DOCUMENT_EQ(result.getDocument()["_id"].getDocument(),
                       ResumeToken(makeToken("2")).toDocument());
}

TEST_F(CheckResumabilityErrorEventPositionTest, ErrorEventPositionAtTokenIsForwardedAndFound) {
    auto stage = makeStage();
    _source->push_back(makeErrorEvent("2"));
    _source->push_back(makeEvent("3"));

    auto result = stage->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_TRUE(isErrorEventResult(result));

    // The token was found, so the following event does not build a gap.
    result = stage->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_FALSE(isErrorEventResult(result));
    ASSERT_FALSE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());
}

TEST_F(CheckResumabilityErrorEventPositionTest, ErrorEventPositionAfterTokenIsHeldBehindGap) {
    getExpCtx()->setChangeStreamOplogFloorAfterRollover(kFloor);
    auto stage = makeStage();
    _source->push_back(makeErrorEvent("3"));

    // The conditions for a gap hold, so the gap is signalled ahead of the error event.
    ASSERT_EQ(getSignalCode(stage), ErrorCodes::ChangeStreamHistoryLost);
    ASSERT_TRUE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());
    getExpCtx()->releasePendingChangeStreamResumeGap();

    // The error event is delivered next.
    auto result = stage->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_TRUE(isErrorEventResult(result));
    ASSERT_DOCUMENT_EQ(result.getDocument()["_id"].getDocument(),
                       ResumeToken(makeToken("3")).toDocument());
    ASSERT_TRUE(stage->getNext().isEOF());
}

TEST_F(CheckResumabilityErrorEventPositionTest, ErrorEventPositionAfterTokenIsForwardedOtherwise) {
    // No floor recorded: the error event is forwarded and no gap is built.
    auto expCtx = make_intrusive<ExpressionContextForTest>();
    DocumentSourceChangeStreamSpec spec;
    spec.setShowErrorsAsEvents(true);
    spec.setStartAfter(ResumeToken(makeToken("2")));
    expCtx->setChangeStreamSpec(spec);
    expCtx->setMongoProcessInterface(std::make_shared<ShardIdProcessInterface>(boost::none));
    auto ds = DocumentSourceChangeStreamCheckResumability::create(expCtx, spec);
    auto stage = boost::dynamic_pointer_cast<exec::agg::ChangeStreamCheckResumabilityStage>(
        exec::agg::buildStage(ds));
    auto source = make_intrusive<ThrowingSourceStage>(expCtx);
    source->push_back(makeErrorEvent("3"));
    exec::agg::MockStage::setSource_forTest(stage, source.get());

    auto result = stage->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_TRUE(isErrorEventResult(result));
    ASSERT_FALSE(expCtx->getPendingChangeStreamResumeGap().has_value());

    // Also forwarded when the resume point is already accounted for.
    auto stage2 = makeStage();
    _source->push_back(makeEvent("2"));
    _source->push_back(makeErrorEvent("3"));
    ASSERT_TRUE(stage2->getNext().isAdvanced());
    result = stage2->getNext();
    ASSERT_TRUE(isErrorEventResult(result));
    ASSERT_FALSE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());
}

TEST_F(CheckResumabilityErrorEventPositionTest, ErrorEventPositionUnsplitFragmentFailsClosed) {
    // The client's token names fragment 1 of the event; the error event's token has no fragment.
    auto clientToken = makeToken("2", 2 /* version */);
    clientToken.fragmentNum = 1;
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAfter(ResumeToken(clientToken));
    auto ds = DocumentSourceChangeStreamCheckResumability::create(getExpCtx(), spec);
    auto stage = boost::dynamic_pointer_cast<exec::agg::ChangeStreamCheckResumabilityStage>(
        exec::agg::buildStage(ds));
    auto source = make_intrusive<ThrowingSourceStage>(getExpCtx());
    source->push_back(makeErrorEvent("2", true /* withSortKey */, 2 /* version */));
    exec::agg::MockStage::setSource_forTest(stage, source.get());

    ASSERT_EQ(getSignalCode(stage), ErrorCodes::ChangeStreamFatalError);
}

TEST_F(CheckResumabilityErrorEventPositionTest,
       ErrorEventPositionNotOptedInUsesOrdinaryComparison) {
    setShowErrorsAsEvents(false);

    // Before the token: swallowed. After the token: forwarded, with no gap built even though a
    // floor is recorded.
    auto stage = makeStage();
    _source->push_back(makeErrorEvent("1"));
    _source->push_back(makeErrorEvent("3"));
    auto result = stage->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_DOCUMENT_EQ(result.getDocument()["_id"].getDocument(),
                       ResumeToken(makeToken("3")).toDocument());
    ASSERT_FALSE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());

    // A fragment mismatch does not fail the stream; the event is passed on for splitting.
    auto clientToken = makeToken("2", 2 /* version */);
    clientToken.fragmentNum = 1;
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAfter(ResumeToken(clientToken));
    auto ds = DocumentSourceChangeStreamCheckResumability::create(getExpCtx(), spec);
    auto splitStage = boost::dynamic_pointer_cast<exec::agg::ChangeStreamCheckResumabilityStage>(
        exec::agg::buildStage(ds));
    auto source = make_intrusive<ThrowingSourceStage>(getExpCtx());
    source->push_back(makeErrorEvent("2", true /* withSortKey */, 2 /* version */));
    exec::agg::MockStage::setSource_forTest(splitStage, source.get());
    ASSERT_TRUE(splitStage->getNext().isAdvanced());
}

/**
 * A 'ThrowingSourceStage' which reports a settable high water mark.
 */
class HighWaterMarkSourceStage final : public ThrowingSourceStage,
                                       public exec::agg::HighWaterMarkProvider {
public:
    using ThrowingSourceStage::ThrowingSourceStage;

    void setHighWaterMark(boost::optional<Timestamp> highWaterMark) {
        _highWaterMark = highWaterMark;
    }

    boost::optional<Timestamp> getHighWaterMarkClusterTime() override {
        return _highWaterMark;
    }

    // Records 'identity' on the ExpressionContext at the start of every pull, as a stage which
    // processes an event would.
    void recordIdentityOnPull(Document identity) {
        _identity = std::move(identity);
    }

protected:
    exec::agg::GetNextResult doGetNext() override {
        if (_identity) {
            pExpCtx->setActiveChangeStreamEvent(*_identity);
        }
        return ThrowingSourceStage::doGetNext();
    }

private:
    boost::optional<Timestamp> _highWaterMark;
    boost::optional<Document> _identity;
};

/**
 * Fixture for tests of the opted-in 'ChangeStreamEnsureResumeTokenPresentStage', fed by a
 * 'HighWaterMarkSourceStage'. The stage resumes from the token with _id "2".
 */
class EnsureResumeTokenPresentTest : public CheckResumabilityGapBuildTest {
protected:
    void setUp() override {
        // The Ensure-stage tests' absence-proof is the surpass or the high-water mark, not the
        // oplog floor: skip the GapBuild fixture's floor (and its 'showErrorsAsEvents' default is
        // re-applied here) so the base machine never mints a history-lost gap in these tests.
        CheckResumabilityTranslationTest::setUp();
        setShowErrorsAsEvents(true);
        setShardId(boost::none);
    }

    // Builds an Ensure stage resuming from 'token' over a fresh source, available as '_source'.
    intrusive_ptr<exec::agg::ChangeStreamEnsureResumeTokenPresentStage> makeEnsureStage(
        ResumeTokenData token) {
        DocumentSourceChangeStreamSpec spec;
        spec.setStartAfter(ResumeToken(token));
        auto ds = DocumentSourceChangeStreamEnsureResumeTokenPresent::create(getExpCtx(), spec);
        auto stage =
            boost::dynamic_pointer_cast<exec::agg::ChangeStreamEnsureResumeTokenPresentStage>(
                exec::agg::buildStage(ds));
        _highWaterMarkSource = make_intrusive<HighWaterMarkSourceStage>(getExpCtx());
        _source = _highWaterMarkSource;
        exec::agg::MockStage::setSource_forTest(stage, _source.get());
        return stage;
    }

    intrusive_ptr<exec::agg::ChangeStreamEnsureResumeTokenPresentStage> makeEnsureStage() {
        return makeEnsureStage(makeToken("2"));
    }

    ResumeTokenData makeTokenAt(Timestamp ts, std::string_view id) const {
        auto data = makeToken(id);
        data.clusterTime = ts;
        return data;
    }

    // An event with the token for 'id' at cluster time 'ts'.
    Document makeEventAt(Timestamp ts, std::string_view id) const {
        MutableDocument doc;
        const auto tokenDoc = ResumeToken(makeTokenAt(ts, id)).toDocument();
        doc.setField("_id"sv, Value(tokenDoc));
        doc.metadata().setSortKey(Value(tokenDoc), true);
        return doc.freeze();
    }

    // Queues 'events' on '_source', in order.
    void pushEvents(std::initializer_list<Document> events) {
        for (auto&& event : events) {
            _source->push_back(Document{event});
        }
    }

    // An event with the token for 'id' at version 2, which is fragment 'fragmentNum' of its event
    // when given.
    Document makeFragmentEvent(std::string_view id,
                               boost::optional<size_t> fragmentNum,
                               bool isError = false) const {
        MutableDocument doc;
        auto data = makeToken(id, 2 /* version */);
        data.fragmentNum = fragmentNum;
        const auto tokenDoc = ResumeToken(data).toDocument();
        doc.setField("_id"sv, Value(tokenDoc));
        if (isError) {
            doc.setField("operationType"sv, Value("error"sv));
        }
        doc.metadata().setSortKey(Value(tokenDoc), true);
        return doc.freeze();
    }

    // Queues an error event for 'id' on '_source', as if built below Ensure or received from a
    // shard.
    void pushErrorEvent(std::string_view id, bool withSortKey = true) {
        _source->push_back(makeErrorEvent(id, withSortKey));
    }

    // A history-lost gap naming the token for 'id', as a shard would send it.
    Document makeResumeGapForToken(std::string_view id) const {
        MutableDocument doc{makeErrorEvent(id)};
        doc.setField("error"sv, Value(Document{{"source"sv, "resume-gap"sv}}));
        return doc.freeze();
    }

    // Queues a recoverable failure below Ensure, which it converts to an error event for 'id'.
    // The identity is recorded during that failure's pull only, as a real stage records it: the
    // handler drops the recorded identity after each conversion.
    void pushFailureOnEvent(std::string_view id) {
        _source->pushError({ErrorCodes::BadValue, "user stage failed"}, makeEvent(id));
    }

    static bool isError(const exec::agg::GetNextResult& result) {
        return result.isAdvanced() &&
            result.getDocument()["operationType"].getType() == BSONType::string;
    }

    // The history-lost gap the detector builds for the client's token: its _id and sort key are the
    // client's token and its source is the resume gap.
    Document makeHistoryLostGapForClientToken() const {
        const auto clientToken = makeToken("2");
        return change_stream::makeResumeGapEvent(clientToken,
                                                 ErrorCodes::ChangeStreamHistoryLost,
                                                 "history lost",
                                                 clientToken.clusterTime);
    }

    // Stashes a history-lost gap for the client's token on the ExpressionContext and queues the
    // signal which announces it, as the detector does.
    void stashGapAndQueueSignal() {
        getExpCtx()->setPendingChangeStreamResumeGap(makeHistoryLostGapForClientToken());
        _source->pushError({ErrorCodes::ChangeStreamHistoryLost, "history lost"});
    }

    void setRouterMode(bool inRouter) {
        getExpCtx()->setInRouter(inRouter);
    }

    // Returns the _id token document of 'result', which must be advanced.
    static Document getResultToken(const exec::agg::GetNextResult& result) {
        ASSERT_TRUE(result.isAdvanced());
        return result.getDocument()["_id"].getDocument();
    }

    // Pulls the next result from 'stage', unwrapping an error event it threw past the user stages
    // above, as the top-level conversion stage does.
    exec::agg::GetNextResult next(
        const intrusive_ptr<exec::agg::ChangeStreamEnsureResumeTokenPresentStage>& stage) {
        try {
            return stage->getNext();
        } catch (const ExceptionFor<ErrorCodes::ChangeStreamErrorEventBypass>&) {
            auto stashed = getExpCtx()->releasePendingChangeStreamRouterErrorEvent();
            ASSERT_TRUE(stashed.has_value());
            return std::move(*stashed);
        }
    }

    intrusive_ptr<HighWaterMarkSourceStage> _highWaterMarkSource;
};

using EnsureResumeTokenPresentTestDeathTest = EnsureResumeTokenPresentTest;

TEST_F(EnsureResumeTokenPresentTest, SmokeTokenPresentReturnsNextEvent) {
    auto stage = makeEnsureStage();
    pushEvents({makeEvent("2"), makeEvent("3")});
    ASSERT_DOCUMENT_EQ(getResultToken(next(stage)), ResumeToken(makeToken("3")).toDocument());
}

TEST_F(EnsureResumeTokenPresentTest, HighWaterMarkNotReadOnPauseOrOnceTokenIsSeen) {
    // The source has no high water mark provider, so reading the high water mark would trip a
    // tassert: it must only be read on EOF while the token is still unaccounted for.
    for (bool showErrorsAsEvents : {false, true}) {
        setShowErrorsAsEvents(showErrorsAsEvents);
        DocumentSourceChangeStreamSpec spec;
        spec.setStartAfter(ResumeToken(makeToken("2")));
        auto ds = DocumentSourceChangeStreamEnsureResumeTokenPresent::create(getExpCtx(), spec);
        auto stage =
            boost::dynamic_pointer_cast<exec::agg::ChangeStreamEnsureResumeTokenPresentStage>(
                exec::agg::buildStage(ds));
        auto source = make_intrusive<ThrowingSourceStage>(getExpCtx());
        source->push_back(exec::agg::GetNextResult::makePauseExecution());
        source->push_back(makeEvent("2"));
        exec::agg::MockStage::setSource_forTest(stage, source.get());

        ASSERT_TRUE(stage->getNext().isPaused());
        ASSERT_TRUE(stage->getNext().isEOF());
    }
}

TEST_F(EnsureResumeTokenPresentTest, NoSecondGapBaseDoesNotBuildGap) {
    // The floor is recorded and the first event is past the token, which makes the base build a
    // history-lost gap when it is not suppressed. Ensure must leave that to the detector, so the
    // only gap is the filtered-token one.
    auto stage = makeEnsureStage();
    pushEvents({makeEvent("3")});
    auto result = next(stage);
    ASSERT_TRUE(isError(result));
    ASSERT_EQ(result.getDocument()["error"]["code"].getInt(),
              ErrorCodes::ChangeStreamResumedTokenFilteredOut);
    ASSERT_FALSE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());
}

TEST_F(EnsureResumeTokenPresentTest, GapMaterializationSignalWithStashReturnsGap) {
    auto stage = makeEnsureStage();
    stashGapAndQueueSignal();
    auto result = next(stage);
    ASSERT_DOCUMENT_EQ(getResultToken(result), ResumeToken(makeToken("2")).toDocument());
    ASSERT_EQ(result.getDocument()["operationType"].getStringData(), "error"sv);
    ASSERT_FALSE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());
}

TEST_F(EnsureResumeTokenPresentTest, GapMaterializationNextResultIsDisplacedEvent) {
    auto stage = makeEnsureStage();
    stashGapAndQueueSignal();
    pushEvents({makeEvent("3")});
    ASSERT_TRUE(next(stage).isAdvanced());
    ASSERT_DOCUMENT_EQ(getResultToken(next(stage)), ResumeToken(makeToken("3")).toDocument());
}

TEST_F(EnsureResumeTokenPresentTest, GapMaterializationSignalWithoutStashPropagates) {
    auto stage = makeEnsureStage();
    _source->pushError({ErrorCodes::ChangeStreamHistoryLost, "history lost"});
    ASSERT_THROWS_CODE(next(stage), DBException, ErrorCodes::ChangeStreamHistoryLost);
}

TEST_F(EnsureResumeTokenPresentTest, GapMaterializationOtherExceptionKeepsStash) {
    auto stage = makeEnsureStage();
    getExpCtx()->setPendingChangeStreamResumeGap(makeHistoryLostGapForClientToken());
    _source->pushError({ErrorCodes::InternalError, "other"});
    ASSERT_THROWS_CODE(next(stage), DBException, ErrorCodes::InternalError);
    ASSERT_TRUE(getExpCtx()->getPendingChangeStreamResumeGap().has_value());
}

TEST_F(EnsureResumeTokenPresentTest, FilteredTokenGapReturnedWhenTokenIsPassed) {
    auto stage = makeEnsureStage();
    pushEvents({makeEventAt(Timestamp(150, 1), "3")});

    auto result = next(stage);
    ASSERT_DOCUMENT_EQ(getResultToken(result), ResumeToken(makeToken("2")).toDocument());
    const auto gap = result.getDocument();
    ASSERT_EQ(gap["operationType"].getStringData(), "error"sv);
    ASSERT_EQ(gap["clusterTime"].getTimestamp(), makeToken("2").clusterTime);
    const auto error = gap["error"].getDocument();
    ASSERT_EQ(error["code"].getInt(), ErrorCodes::ChangeStreamResumedTokenFilteredOut);
    ASSERT_EQ(error["skippedClusterTimeRange"]["from"].getTimestamp(), makeToken("2").clusterTime);
    ASSERT_EQ(error["skippedClusterTimeRange"]["to"].getTimestamp(), Timestamp(150, 1));
}

TEST_F(EnsureResumeTokenPresentTest, FilteredTokenGapDisplacedEventIsNextResult) {
    auto stage = makeEnsureStage();
    pushEvents({makeEventAt(Timestamp(150, 1), "3"), makeEventAt(Timestamp(160, 1), "4")});

    ASSERT_TRUE(next(stage).isAdvanced());
    auto displaced = next(stage);
    ASSERT_DOCUMENT_EQ(getResultToken(displaced),
                       ResumeToken(makeTokenAt(Timestamp(150, 1), "3")).toDocument());
    ASSERT_TRUE(next(stage).isAdvanced());
    ASSERT_TRUE(next(stage).isEOF());
}

TEST_F(EnsureResumeTokenPresentTest, FilteredTokenGapDisplacedEventIdentityIsRecorded) {
    auto stage = makeEnsureStage();
    pushEvents({makeEventAt(Timestamp(150, 1), "3")});
    ASSERT_TRUE(isError(next(stage)));
    getExpCtx()->clearActiveChangeStreamEvent();

    // Releasing the displaced event records its identity again, so a failure in the stages it is
    // about to cross is attributed to it.
    ASSERT_FALSE(isError(next(stage)));
    const auto& active = getExpCtx()->getActiveChangeStreamEvent();
    ASSERT_TRUE(active.has_value());
    ASSERT_DOCUMENT_EQ((*active)["_id"].getDocument(),
                       ResumeToken(makeTokenAt(Timestamp(150, 1), "3")).toDocument());
}

TEST_F(EnsureResumeTokenPresentTest, FilteredTokenGapAtMostOnePerStream) {
    auto stage = makeEnsureStage();
    pushEvents({makeEventAt(Timestamp(150, 1), "3"), makeEventAt(Timestamp(160, 1), "4")});

    // Gap, then the two events. None of the latter is an error event.
    ASSERT_EQ(next(stage).getDocument()["operationType"].getStringData(), "error"sv);
    for (int i = 0; i < 2; ++i) {
        auto result = next(stage);
        ASSERT_TRUE(result.isAdvanced());
        ASSERT_TRUE(result.getDocument()["operationType"].missing());
    }
}

TEST_F(EnsureResumeTokenPresentTest, FilteredTokenGapNotOptedInFailsWithFatalError) {
    setShowErrorsAsEvents(false);
    auto stage = makeEnsureStage();
    pushEvents({makeEventAt(Timestamp(150, 1), "3")});
    ASSERT_THROWS_CODE(next(stage), DBException, ErrorCodes::ChangeStreamFatalError);
}

TEST_F(EnsureResumeTokenPresentTest, BuildErrorEventConvertsRecoverableFailure) {
    auto stage = makeEnsureStage();
    pushEvents({makeEvent("2")});
    getExpCtx()->setActiveChangeStreamEvent(makeEvent("3"));
    _source->pushError({ErrorCodes::BadValue, "user stage failed"});

    auto result = next(stage);
    ASSERT_DOCUMENT_EQ(getResultToken(result), ResumeToken(makeToken("3")).toDocument());
    ASSERT_EQ(result.getDocument()["operationType"].getStringData(), "error"sv);
    ASSERT_EQ(result.getDocument()["error"]["code"].getInt(), ErrorCodes::BadValue);
}

TEST_F(EnsureResumeTokenPresentTest, BuildErrorEventClearsRecordedIdentityAndSource) {
    auto stage = makeEnsureStage();
    pushEvents({makeEvent("2")});
    getExpCtx()->setActiveChangeStreamEvent(makeEvent("3"));
    getExpCtx()->setActiveChangeStreamErrorSource(ChangeStreamErrorSource::kInternalPipeline);
    _source->pushError({ErrorCodes::BadValue, "user stage failed"});

    auto result = next(stage);
    ASSERT_EQ(result.getDocument()["error"]["source"].getStringData(),
              toString(ChangeStreamErrorSource::kInternalPipeline));
    ASSERT_FALSE(getExpCtx()->getActiveChangeStreamEvent().has_value());
    ASSERT_FALSE(getExpCtx()->getActiveChangeStreamErrorSource().has_value());
}

TEST_F(EnsureResumeTokenPresentTest, SwallowedConversionDoesNotBlameLaterFailureOnStaleIdentity) {
    auto stage = makeEnsureStage();
    // The first failure converts into an error event before the token, which is swallowed. The
    // second has no recorded identity, so it must fail closed instead of reusing the first one.
    pushFailureOnEvent("1");
    _source->pushError({ErrorCodes::BadValue, "second failure"});
    ASSERT_THROWS_CODE(next(stage), DBException, ErrorCodes::BadValue);
}

TEST_F(EnsureResumeTokenPresentTest, BuildErrorEventRethrowsNonConvertibleFailure) {
    auto stage = makeEnsureStage();
    getExpCtx()->setActiveChangeStreamEvent(makeEvent("3"));
    _source->pushError({ErrorCodes::Interrupted, "interrupted"});
    ASSERT_THROWS_CODE(next(stage), DBException, ErrorCodes::Interrupted);
}

TEST_F(EnsureResumeTokenPresentTest, BuildErrorEventRethrowsFatalError) {
    auto stage = makeEnsureStage();
    getExpCtx()->setActiveChangeStreamEvent(makeEvent("3"));
    _source->pushError({ErrorCodes::ChangeStreamFatalError, "fatal"});
    ASSERT_THROWS_CODE(next(stage), DBException, ErrorCodes::ChangeStreamFatalError);
}

TEST_F(EnsureResumeTokenPresentTest, ErrorEventOlderThanTokenOnBackfillingScanIsSwallowed) {
    // A backfilling scan starts before the resume point, so a failure can be attributed to an event
    // older than the client's token. Ensure must swallow its error event, not assert that every
    // event is at or after the token.
    DocumentSourceChangeStreamSpec spec;
    spec.setShowErrorsAsEvents(true);
    spec.setBackfillingStartAtOperationTime(Timestamp(50, 1));
    getExpCtx()->setChangeStreamSpec(spec);

    auto stage = makeEnsureStage();
    getExpCtx()->setActiveChangeStreamEvent(makeEventAt(Timestamp(90, 1), "1"));
    _source->pushError({ErrorCodes::BadValue, "user stage failed"});
    pushEvents({makeEvent("2"), makeEvent("3")});

    auto result = next(stage);
    ASSERT_FALSE(isError(result));
    ASSERT_DOCUMENT_EQ(getResultToken(result), ResumeToken(makeToken("3")).toDocument());
}

TEST_F(EnsureResumeTokenPresentTest, ErrorEventPositionAtTokenIsSwallowedAndTokenSeen) {
    for (bool built : {false, true}) {
        auto stage = makeEnsureStage();
        if (built) {
            pushFailureOnEvent("2");
        } else {
            pushErrorEvent("2");
        }
        pushEvents({makeEvent("3")});
        // No filtered-token gap: the error event at the token counts as seeing it.
        auto result = next(stage);
        ASSERT_FALSE(isError(result)) << built;
        ASSERT_DOCUMENT_EQ(getResultToken(result), ResumeToken(makeToken("3")).toDocument());
    }
}

TEST_F(EnsureResumeTokenPresentTest, ErrorEventPositionAfterTokenAccountedForIsReturned) {
    for (bool built : {false, true}) {
        auto stage = makeEnsureStage();
        pushEvents({makeEvent("2")});
        if (built) {
            pushFailureOnEvent("3");
        } else {
            pushErrorEvent("3");
        }
        auto result = next(stage);
        ASSERT_TRUE(isError(result)) << built;
        ASSERT_DOCUMENT_EQ(getResultToken(result), ResumeToken(makeToken("3")).toDocument());
    }
}

TEST_F(EnsureResumeTokenPresentTest, ErrorEventPositionAfterTokenNotAccountedForGapsFirst) {
    for (bool built : {false, true}) {
        auto stage = makeEnsureStage();
        if (built) {
            pushFailureOnEvent("3");
        } else {
            pushErrorEvent("3");
        }
        auto gap = next(stage);
        ASSERT_TRUE(isError(gap)) << built;
        ASSERT_EQ(gap.getDocument()["error"]["code"].getInt(),
                  ErrorCodes::ChangeStreamResumedTokenFilteredOut);
        auto errorEvent = next(stage);
        ASSERT_TRUE(isError(errorEvent));
        ASSERT_DOCUMENT_EQ(getResultToken(errorEvent), ResumeToken(makeToken("3")).toDocument());
        ASSERT_EQ(errorEvent.getDocument()["error"]["source"].getStringData(), "user-pipeline"sv);
    }
}

TEST_F(EnsureResumeTokenPresentTest, ErrorEventPositionResumeGapForTokenIsForwardedPerShard) {
    auto stage = makeEnsureStage();
    pushEvents({makeResumeGapForToken("2"), makeResumeGapForToken("2"), makeEvent("3")});
    for (int i = 0; i < 2; ++i) {
        auto gap = next(stage);
        ASSERT_TRUE(isError(gap));
        ASSERT_DOCUMENT_EQ(getResultToken(gap), ResumeToken(makeToken("2")).toDocument());
    }
    // The token is accounted for, so no filtered-token gap precedes the next event.
    auto result = next(stage);
    ASSERT_FALSE(isError(result));
    ASSERT_DOCUMENT_EQ(getResultToken(result), ResumeToken(makeToken("3")).toDocument());
}

TEST_F(EnsureResumeTokenPresentTest, HighWaterMarkEofLaterHighWaterMarkReturnsGap) {
    auto stage = makeEnsureStage();
    _highWaterMarkSource->setHighWaterMark(Timestamp(150, 1));

    auto result = next(stage);
    ASSERT_DOCUMENT_EQ(getResultToken(result), ResumeToken(makeToken("2")).toDocument());
    const auto error = result.getDocument()["error"].getDocument();
    ASSERT_EQ(error["code"].getInt(), ErrorCodes::ChangeStreamResumedTokenFilteredOut);
    ASSERT_EQ(error["skippedClusterTimeRange"]["from"].getTimestamp(), makeToken("2").clusterTime);
    ASSERT_EQ(error["skippedClusterTimeRange"]["to"].getTimestamp(), Timestamp(150, 1));

    // Nothing is displaced behind the gap and no second gap follows.
    ASSERT_TRUE(next(stage).isEOF());
}

TEST_F(EnsureResumeTokenPresentTest, HighWaterMarkEofGapThenHistoryLostGapAreBothForwarded) {
    auto stage = makeEnsureStage();
    _highWaterMarkSource->setHighWaterMark(Timestamp(150, 1));

    // The end of stream builds a filtered-token gap at the high water mark.
    auto eofGap = next(stage);
    ASSERT_EQ(eofGap.getDocument()["error"]["code"].getInt(),
              ErrorCodes::ChangeStreamResumedTokenFilteredOut);

    // A shard's detector then signals a history-lost gap for the same token. Both name a valid
    // resume point, so the router forwards both and does not deduplicate them.
    stashGapAndQueueSignal();
    auto detectorGap = next(stage);
    ASSERT_DOCUMENT_EQ(getResultToken(detectorGap), ResumeToken(makeToken("2")).toDocument());
    ASSERT_EQ(detectorGap.getDocument()["error"]["code"].getInt(),
              ErrorCodes::ChangeStreamHistoryLost);
}

TEST_F(EnsureResumeTokenPresentTest, HighWaterMarkEofAbsentOrNotLaterReturnsEof) {
    for (boost::optional<Timestamp> highWaterMark :
         {boost::optional<Timestamp>{}, boost::optional<Timestamp>{makeToken("2").clusterTime}}) {
        auto stage = makeEnsureStage();
        _highWaterMarkSource->setHighWaterMark(highWaterMark);
        ASSERT_TRUE(next(stage).isEOF());
    }
}

TEST_F(EnsureResumeTokenPresentTest, HighWaterMarkEofTokenSeenReturnsEof) {
    auto stage = makeEnsureStage();
    pushEvents({makeEvent("2")});
    _highWaterMarkSource->setHighWaterMark(Timestamp(150, 1));
    ASSERT_TRUE(next(stage).isEOF());
}

TEST_F(EnsureResumeTokenPresentTest, HighWaterMarkEofNotOptedInFailsWithFatalError) {
    setShowErrorsAsEvents(false);
    auto stage = makeEnsureStage();
    _highWaterMarkSource->setHighWaterMark(Timestamp(150, 1));
    ASSERT_THROWS_CODE(next(stage), DBException, ErrorCodes::ChangeStreamFatalError);
}

TEST_F(EnsureResumeTokenPresentTest, HighWaterMarkTokenOptedInFirstEventIsOrdinaryOutput) {
    auto stage = makeEnsureStage(ResumeToken::makeHighWaterMarkToken(
                                     Timestamp(100, 1), ResumeTokenData::kDefaultTokenVersion)
                                     .getData());
    pushEvents({makeEventAt(Timestamp(150, 1), "3")});

    auto result = next(stage);
    ASSERT_FALSE(isError(result));
    ASSERT_DOCUMENT_EQ(getResultToken(result),
                       ResumeToken(makeTokenAt(Timestamp(150, 1), "3")).toDocument());
}

DEATH_TEST_REGEX_F(EnsureResumeTokenPresentTestDeathTest,
                   HighWaterMarkTokenNotOptedInIsRejectedAtCreation,
                   "Tripwire assertion.*5666902") {
    setShowErrorsAsEvents(false);
    ASSERT_THROWS_CODE(makeEnsureStage(ResumeToken::makeHighWaterMarkToken(
                                           Timestamp(100, 1), ResumeTokenData::kDefaultTokenVersion)
                                           .getData()),
                       AssertionException,
                       5666902);
}

TEST_F(EnsureResumeTokenPresentTest,
       FragmentClientTokenFragmentedErrorEventWithoutFragmentFailsClosed) {
    auto clientToken = makeToken("2", 2 /* version */);
    clientToken.fragmentNum = 1;
    auto stage = makeEnsureStage(clientToken);
    pushEvents({makeFragmentEvent("2", boost::none, true /* isError */)});
    ASSERT_THROWS_CODE(next(stage), DBException, ErrorCodes::ChangeStreamFatalError);
}

TEST_F(EnsureResumeTokenPresentTest,
       FragmentClientTokenFragmentedOrdinaryEventWithoutFragmentIsSwallowed) {
    // Only an error event fails the stream closed. An ordinary event which was not split is
    // swallowed, and the token is reported as filtered out once the stream passes it.
    auto clientToken = makeToken("2", 2 /* version */);
    clientToken.fragmentNum = 1;
    auto stage = makeEnsureStage(clientToken);
    pushEvents({makeFragmentEvent("2", boost::none, false /* isError */),
                makeFragmentEvent("3", boost::none)});
    auto gap = next(stage);
    ASSERT_TRUE(isError(gap));
    ASSERT_EQ(gap.getDocument()["error"]["code"].getInt(),
              ErrorCodes::ChangeStreamResumedTokenFilteredOut);
    ASSERT_FALSE(isError(next(stage)));
}

TEST_F(EnsureResumeTokenPresentTest, FragmentOfTokenEventIsSwallowedAndTokenSeen) {
    auto stage = makeEnsureStage();
    pushEvents({makeFragmentEvent("2", 0), makeFragmentEvent("2", 1), makeEvent("3")});

    // No filtered-token gap: the fragments count as seeing the token.
    auto result = next(stage);
    ASSERT_FALSE(isError(result));
    ASSERT_DOCUMENT_EQ(getResultToken(result), ResumeToken(makeToken("3")).toDocument());
}

TEST_F(EnsureResumeTokenPresentTest, FragmentOfOtherEventIsNotSwallowed) {
    // The events are version 2, so the client's token must be too: versions are not ordered.
    auto stage = makeEnsureStage(makeToken("2", 2 /* version */));
    pushEvents({makeFragmentEvent("3", 0)});

    // The fragment belongs to a later event, so it surpasses the token and gets a gap first.
    ASSERT_TRUE(isError(next(stage)));
    ASSERT_FALSE(isError(next(stage)));
}

TEST_F(EnsureResumeTokenPresentTest, RouterIdentityRecordedForReturnedEvent) {
    setRouterMode(true);
    auto stage = makeEnsureStage();
    pushEvents({makeEvent("2"), makeEvent("3")});

    auto result = next(stage);
    ASSERT_TRUE(result.isAdvanced());
    const auto& active = getExpCtx()->getActiveChangeStreamEvent();
    ASSERT_TRUE(active.has_value());
    ASSERT_DOCUMENT_EQ((*active)["_id"].getDocument(), getResultToken(result));
}

TEST_F(EnsureResumeTokenPresentTest, RouterIdentityClearedAtStartOfPull) {
    setRouterMode(true);
    auto stage = makeEnsureStage();

    // The pull drops the event at the token and then fails: the failure must not be attributed to
    // the event or the error source which were recorded earlier.
    getExpCtx()->setActiveChangeStreamEvent(makeEvent("1"));
    getExpCtx()->setActiveChangeStreamErrorSource(ChangeStreamErrorSource::kInternalPipeline);
    pushEvents({makeEvent("2")});
    _source->pushError({ErrorCodes::Interrupted, "interrupted"});
    ASSERT_THROWS_CODE(next(stage), DBException, ErrorCodes::Interrupted);
    ASSERT_FALSE(getExpCtx()->getActiveChangeStreamEvent().has_value());
    ASSERT_FALSE(getExpCtx()->getActiveChangeStreamErrorSource().has_value());
}

TEST_F(EnsureResumeTokenPresentTest, RouterIdentityNotRecordedOffRouterOrNotOptedIn) {
    for (bool inRouter : {false, true}) {
        setRouterMode(inRouter);
        setShowErrorsAsEvents(inRouter ? false : true);
        auto stage = makeEnsureStage();
        pushEvents({makeEvent("2"), makeEvent("3")});

        // Nothing is cleared either: the pre-existing identity is left alone.
        getExpCtx()->setActiveChangeStreamEvent(makeEvent("1"));
        ASSERT_TRUE(next(stage).isAdvanced());
        const auto& active = getExpCtx()->getActiveChangeStreamEvent();
        ASSERT_TRUE(active.has_value());
        ASSERT_DOCUMENT_EQ((*active)["_id"].getDocument(),
                           ResumeToken(makeToken("1")).toDocument());
    }
}

TEST_F(EnsureResumeTokenPresentTest, RouterBypassBuiltErrorEventIsStashed) {
    setRouterMode(true);
    auto stage = makeEnsureStage();
    pushEvents({makeEvent("2")});
    // The identity is cleared when the pull starts, so the source must record it during the pull.
    _highWaterMarkSource->recordIdentityOnPull(makeEvent("3"));
    _source->pushError({ErrorCodes::BadValue, "user stage failed"});
    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::ChangeStreamErrorEventBypass);
    auto stashed = getExpCtx()->releasePendingChangeStreamRouterErrorEvent();
    ASSERT_TRUE(stashed.has_value());
    ASSERT_DOCUMENT_EQ((*stashed)["_id"].getDocument(), ResumeToken(makeToken("3")).toDocument());
    ASSERT_EQ((*stashed)["error"]["code"].getInt(), ErrorCodes::BadValue);
}

TEST_F(EnsureResumeTokenPresentTest, RouterBypassForwardedErrorEventIsStashed) {
    setRouterMode(true);
    auto stage = makeEnsureStage();
    pushEvents({makeEvent("2")});
    pushErrorEvent("3");
    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::ChangeStreamErrorEventBypass);
    auto stashed = getExpCtx()->releasePendingChangeStreamRouterErrorEvent();
    ASSERT_TRUE(stashed.has_value());
    ASSERT_EQ((*stashed)["operationType"].getStringData(), "error"sv);
    ASSERT_TRUE(stashed->metadata().hasSortKey());
}

TEST_F(EnsureResumeTokenPresentTest, RouterBypassHistoryLostGapIsStashed) {
    setRouterMode(true);
    auto stage = makeEnsureStage();
    stashGapAndQueueSignal();
    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::ChangeStreamErrorEventBypass);
    ASSERT_TRUE(getExpCtx()->releasePendingChangeStreamRouterErrorEvent().has_value());
}

TEST_F(EnsureResumeTokenPresentTest, RouterBypassFilteredTokenGapIsStashed) {
    setRouterMode(true);
    auto stage = makeEnsureStage();
    pushEvents({makeEventAt(Timestamp(150, 1), "3")});
    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::ChangeStreamErrorEventBypass);
    auto stashed = getExpCtx()->releasePendingChangeStreamRouterErrorEvent();
    ASSERT_TRUE(stashed.has_value());
    ASSERT_EQ((*stashed)["error"]["code"].getInt(),
              ErrorCodes::ChangeStreamResumedTokenFilteredOut);

    // The displaced event is an ordinary result of the next pull.
    ASSERT_FALSE(isError(next(stage)));
}

TEST_F(EnsureResumeTokenPresentTest, RouterBypassEofGapIsStashed) {
    setRouterMode(true);
    auto stage = makeEnsureStage();
    _highWaterMarkSource->setHighWaterMark(Timestamp(150, 1));
    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::ChangeStreamErrorEventBypass);
    auto stashed = getExpCtx()->releasePendingChangeStreamRouterErrorEvent();
    ASSERT_TRUE(stashed.has_value());
    ASSERT_EQ((*stashed)["error"]["code"].getInt(),
              ErrorCodes::ChangeStreamResumedTokenFilteredOut);
}

TEST_F(EnsureResumeTokenPresentTest, BypassNotOptedInReturnsNormally) {
    for (bool inRouter : {false, true}) {
        setRouterMode(inRouter);
        setShowErrorsAsEvents(false);
        auto stage = makeEnsureStage();
        pushEvents({makeEvent("2")});
        pushErrorEvent("3");
        ASSERT_TRUE(isError(stage->getNext()));
        ASSERT_FALSE(getExpCtx()->getPendingChangeStreamRouterErrorEvent().has_value());
    }
}

TEST_F(EnsureResumeTokenPresentTest, MongodIdentityNotRecordedForOrdinaryEvent) {
    // The transform below records the identity on mongod; this stage leaves it alone.
    auto stage = makeEnsureStage();
    pushEvents({makeEvent("2"), makeEvent("3")});
    getExpCtx()->setActiveChangeStreamEvent(makeEvent("1"));
    ASSERT_FALSE(isError(stage->getNext()));
    ASSERT_DOCUMENT_EQ((*getExpCtx()->getActiveChangeStreamEvent())["_id"].getDocument(),
                       ResumeToken(makeToken("1")).toDocument());
}

TEST_F(EnsureResumeTokenPresentTest, FilteredTokenGapClearsDisplacedEventIdentity) {
    // The transform recorded the identity of the event which surpassed the token. A failure on the
    // gap must not be reported with that event's resume token, or a client resuming from the
    // resulting error event would skip it.
    auto stage = makeEnsureStage();
    _highWaterMarkSource->recordIdentityOnPull(makeEventAt(Timestamp(150, 1), "3"));
    getExpCtx()->setActiveChangeStreamErrorSource(ChangeStreamErrorSource::kInternalPipeline);
    pushEvents({makeEventAt(Timestamp(150, 1), "3")});
    ASSERT_TRUE(isError(next(stage)));
    ASSERT_FALSE(getExpCtx()->getActiveChangeStreamEvent().has_value());
    ASSERT_FALSE(getExpCtx()->getActiveChangeStreamErrorSource().has_value());
}

TEST_F(EnsureResumeTokenPresentTest, EofGapClearsStaleIdentity) {
    auto stage = makeEnsureStage();
    _highWaterMarkSource->recordIdentityOnPull(makeEvent("1"));
    _highWaterMarkSource->setHighWaterMark(Timestamp(150, 1));
    ASSERT_TRUE(isError(next(stage)));
    ASSERT_FALSE(getExpCtx()->getActiveChangeStreamEvent().has_value());
}

TEST_F(EnsureResumeTokenPresentTest, HighWaterMarkTokenErrorEventAtStartIsForwarded) {
    // A high-water-mark token names no event. An error event whose token matches its position, but
    // not its exact encoding, is not the token and must be forwarded rather than swallowed.
    const auto clientToken =
        ResumeToken::makeHighWaterMarkToken(makeToken("2").clusterTime, 2 /* version */).getData();
    auto stage = makeEnsureStage(clientToken);

    auto errorToken =
        ResumeToken::makeHighWaterMarkToken(makeToken("2").clusterTime, 1 /* version */);
    MutableDocument errorEvent;
    errorEvent.setField("_id"sv, Value(errorToken.toDocument()));
    errorEvent.setField("operationType"sv, Value("error"sv));
    errorEvent.setField("error"sv,
                        Value(Document{{"source"sv, "resume-gap"sv},
                                       {"code"sv, int(ErrorCodes::ChangeStreamHistoryLost)}}));
    errorEvent.metadata().setSortKey(Value(errorToken.toDocument()), true);
    pushEvents({errorEvent.freeze(), makeEventAt(Timestamp(150, 1), "3")});

    auto forwarded = next(stage);
    ASSERT_TRUE(isError(forwarded));
    ASSERT_DOCUMENT_EQ(getResultToken(forwarded), errorToken.toDocument());

    auto result = next(stage);
    ASSERT_FALSE(isError(result));
    ASSERT_DOCUMENT_EQ(getResultToken(result),
                       ResumeToken(makeTokenAt(Timestamp(150, 1), "3")).toDocument());
}


// The 'changeStreams.error.converted' counters the resume stage can bump.
struct ConvertedCounts {
    int64_t userPipeline = 0;
    int64_t historyLost = 0;
    int64_t resumedTokenFilteredOut = 0;
};

// Snapshots the converted counters when the test starts, so each test asserts only what it counted.
class EnsureResumeTokenPresentMetricsTest : public EnsureResumeTokenPresentTest {
protected:
    void setUp() override {
        EnsureResumeTokenPresentTest::setUp();
        _before = read();
    }

    bool metricsUnavailable() {
        return !_capturer.canReadMetrics();
    }

    // Asserts how much each counter moved since the test started.
    void assertCounted(ConvertedCounts expected) {
        const auto now = read();
        ASSERT_EQ(now.userPipeline - _before.userPipeline, expected.userPipeline);
        ASSERT_EQ(now.historyLost - _before.historyLost, expected.historyLost);
        ASSERT_EQ(now.resumedTokenFilteredOut - _before.resumedTokenFilteredOut,
                  expected.resumedTokenFilteredOut);
    }

    static bool isFilteredTokenGap(const exec::agg::GetNextResult& result) {
        return result.getDocument()["error"]["code"].getInt() ==
            ErrorCodes::ChangeStreamResumedTokenFilteredOut;
    }

private:
    ConvertedCounts read() {
        if (metricsUnavailable()) {
            return {};
        }
        const auto readCounter = [&](otel::metrics::MetricName name) -> int64_t {
            try {
                return _capturer.readInt64Counter(name);
            } catch (const ExceptionFor<ErrorCodes::KeyNotFound>&) {
                return 0;
            }
        };
        return {
            .userPipeline =
                readCounter(otel::metrics::MetricNames::kChangeStreamErrorConvertedUserPipeline),
            .historyLost =
                readCounter(otel::metrics::MetricNames::kChangeStreamErrorConvertedHistoryLost),
            .resumedTokenFilteredOut = readCounter(
                otel::metrics::MetricNames::kChangeStreamErrorConvertedResumedTokenFilteredOut),
        };
    }

    otel::metrics::OtelMetricsCapturer _capturer;
    ConvertedCounts _before;
};

TEST_F(EnsureResumeTokenPresentMetricsTest, ErrorEventBuiltHereIsCountedOnDelivery) {
    if (metricsUnavailable()) {
        return;
    }
    auto stage = makeEnsureStage();
    pushEvents({makeEvent("2")});
    pushFailureOnEvent("3");

    ASSERT_TRUE(isError(stage->getNext()));
    assertCounted({.userPipeline = 1});
}

TEST_F(EnsureResumeTokenPresentMetricsTest, ErrorEventSwallowedAtOrBeforeTokenIsNotCounted) {
    if (metricsUnavailable()) {
        return;
    }
    auto stage = makeEnsureStage();
    pushFailureOnEvent("1");
    pushFailureOnEvent("2");
    pushEvents({makeEvent("3")});

    ASSERT_FALSE(isError(stage->getNext()));
    assertCounted({});
}

TEST_F(EnsureResumeTokenPresentMetricsTest, ForwardedErrorEventAndGapAreNotCounted) {
    if (metricsUnavailable()) {
        return;
    }
    // Built below this stage, or on a shard: counted where they were built.
    auto stage = makeEnsureStage();
    pushEvents({makeResumeGapForToken("2")});
    pushErrorEvent("3");

    ASSERT_TRUE(isError(stage->getNext()));
    ASSERT_TRUE(isError(stage->getNext()));
    assertCounted({});
}

TEST_F(EnsureResumeTokenPresentMetricsTest, GapIsCountedBeforeTheErrorEventItHeldBack) {
    if (metricsUnavailable()) {
        return;
    }
    auto stage = makeEnsureStage();
    pushFailureOnEvent("3");

    ASSERT_TRUE(isFilteredTokenGap(stage->getNext()));
    assertCounted({.resumedTokenFilteredOut = 1});
    ASSERT_TRUE(isError(stage->getNext()));
    assertCounted({.userPipeline = 1, .resumedTokenFilteredOut = 1});
}

TEST_F(EnsureResumeTokenPresentMetricsTest, HeldBackForwardedErrorEventIsNotCounted) {
    if (metricsUnavailable()) {
        return;
    }
    auto stage = makeEnsureStage();
    pushErrorEvent("3");

    ASSERT_TRUE(isFilteredTokenGap(stage->getNext()));
    ASSERT_TRUE(isError(stage->getNext()));
    assertCounted({.resumedTokenFilteredOut = 1});
}

TEST_F(EnsureResumeTokenPresentMetricsTest, HistoryLostGapIsCountedOnce) {
    if (metricsUnavailable()) {
        return;
    }
    auto stage = makeEnsureStage();
    stashGapAndQueueSignal();
    pushEvents({makeEvent("3")});

    ASSERT_TRUE(isError(stage->getNext()));
    ASSERT_FALSE(isError(stage->getNext()));
    assertCounted({.historyLost = 1});
}

}  // namespace
}  // namespace mongo
