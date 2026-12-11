// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/change_stream_convert_errors_stage.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/agg/mock_stage.h"
#include "mongo/db/exec/agg/stage.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/document_value_test_util.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/pipeline/change_stream_error_source.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/document_source_change_stream_convert_errors.h"
#include "mongo/db/pipeline/document_source_change_stream_gen.h"
#include "mongo/db/pipeline/document_source_mock.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/query/explain_options.h"
#include "mongo/db/query/query_shape/serialization_options.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/uuid.h"

#include <string>
#include <string_view>

#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {
namespace {

using namespace std::literals::string_view_literals;

// An event identity as the transform records it: the resume token is both '_id' and the
// single-element sort key.
Document recordedIdentity(Value token) {
    MutableDocument md(Document{{"_id"sv, token}});
    md.metadata().setSortKey(token, true /* isSingleElementKey */);
    return md.freeze();
}

/**
 * A stage that always fails with the given error code, modelling a failure raised by a stage below
 * the top-level conversion stage.
 */
class ThrowingStage final : public exec::agg::Stage {
public:
    ThrowingStage(const boost::intrusive_ptr<ExpressionContext>& expCtx, ErrorCodes::Error code)
        : Stage("$throwing", expCtx), _code(code) {}

    exec::agg::GetNextResult doGetNext() final {
        uasserted(_code, "stage failure");
        MONGO_UNREACHABLE;
    }

private:
    ErrorCodes::Error _code;
};

class ChangeStreamConvertErrorsStageTest : public unittest::Test {
protected:
    boost::intrusive_ptr<exec::agg::ChangeStreamConvertErrorsStage> makeConverter() {
        return make_intrusive<exec::agg::ChangeStreamConvertErrorsStage>(
            "$_internalChangeStreamConvertErrors", _expCtx);
    }

    void enableErrorEvents() {
        DocumentSourceChangeStreamSpec spec;
        spec.setShowErrorsAsEvents(true);
        _expCtx->setChangeStreamSpec(spec);
    }

    boost::intrusive_ptr<ExpressionContext> _expCtx = make_intrusive<ExpressionContextForTest>();
};

TEST_F(ChangeStreamConvertErrorsStageTest, ConvertsEligibleFailureWithRecordedIdentity) {
    enableErrorEvents();
    // The identity the transform would have recorded for the event in flight.
    _expCtx->setActiveChangeStreamEvent(recordedIdentity(Value(Document{{"_id"sv, 42}})));

    auto throwing = make_intrusive<ThrowingStage>(_expCtx, ErrorCodes::TypeMismatch);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, throwing.get());

    auto result = converter->getNext();
    ASSERT_TRUE(result.isAdvanced());
    const auto& doc = result.getDocument();
    ASSERT_EQ(doc["operationType"].getString(), "error");
    ASSERT_EQ(doc["error"]["code"].getInt(), static_cast<int>(ErrorCodes::TypeMismatch));
    ASSERT_EQ(doc["error"]["source"].getString(), "user-pipeline");
    // The identity is cleared after delivery, so a later failure is not blamed on this event.
    ASSERT_FALSE(_expCtx->getActiveChangeStreamEvent());
}

TEST_F(ChangeStreamConvertErrorsStageTest, RethrowsEligibleFailureWithoutIdentity) {
    enableErrorEvents();
    // No identity recorded: the failure cannot be attributed, so it must propagate (fail closed).

    auto throwing = make_intrusive<ThrowingStage>(_expCtx, ErrorCodes::TypeMismatch);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, throwing.get());

    ASSERT_THROWS_CODE(converter->getNext(), AssertionException, ErrorCodes::TypeMismatch);
}

TEST_F(ChangeStreamConvertErrorsStageTest, MaterializesPendingResumeGap) {
    enableErrorEvents();
    _expCtx->setPendingChangeStreamResumeGap(Document{{"gap"sv, true}});

    auto throwing = make_intrusive<ThrowingStage>(_expCtx, ErrorCodes::ChangeStreamHistoryLost);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, throwing.get());

    auto result = converter->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_TRUE(result.getDocument()["gap"].getBool());
}

TEST_F(ChangeStreamConvertErrorsStageTest, ReleasesPendingRouterErrorEventOnBypass) {
    enableErrorEvents();
    _expCtx->setPendingChangeStreamRouterErrorEvent(Document{{"bypass"sv, true}});

    auto throwing =
        make_intrusive<ThrowingStage>(_expCtx, ErrorCodes::ChangeStreamErrorEventBypass);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, throwing.get());

    auto result = converter->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_TRUE(result.getDocument()["bypass"].getBool());
}

// An oversized bypassed error event fails closed instead of being re-wrapped, even without an
// 'operationType' field.
TEST_F(ChangeStreamConvertErrorsStageTest, OversizedBypassedErrorEventIsNotRewrapped) {
    enableErrorEvents();
    // A single string this large is rejected, so split it.
    const std::string half(BSONObjMaxInternalSize / 2, 'x');
    _expCtx->setPendingChangeStreamRouterErrorEvent(Document{{"a"sv, half}, {"b"sv, half}});

    auto throwing =
        make_intrusive<ThrowingStage>(_expCtx, ErrorCodes::ChangeStreamErrorEventBypass);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, throwing.get());

    ASSERT_THROWS_CODE(
        converter->getNext(), AssertionException, ErrorCodes::ChangeStreamFatalError);
}

// The bypass delivers an operationType:"error" event, which means the recorded identity and error
// source for the in-flight event have been consumed. They must be cleared so a later failure is
// never attributed to this (already-delivered) event.
TEST_F(ChangeStreamConvertErrorsStageTest, BypassClearsRecordedIdentity) {
    enableErrorEvents();
    _expCtx->setActiveChangeStreamEvent(Document{{"_id"sv, 42}});
    _expCtx->setActiveChangeStreamErrorSource(ChangeStreamErrorSource::kUserPipeline);
    _expCtx->setPendingChangeStreamRouterErrorEvent(Document{{"bypass"sv, true}});

    auto throwing =
        make_intrusive<ThrowingStage>(_expCtx, ErrorCodes::ChangeStreamErrorEventBypass);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, throwing.get());

    auto result = converter->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_TRUE(result.getDocument()["bypass"].getBool());
    ASSERT_FALSE(_expCtx->getActiveChangeStreamEvent());
    ASSERT_FALSE(_expCtx->getActiveChangeStreamErrorSource());
}

// Same invariant for the resume-gap path: once the gap event is delivered, the recorded identity
// and error source must not survive to mislabel a later failure.
TEST_F(ChangeStreamConvertErrorsStageTest, ResumeGapClearsRecordedIdentity) {
    enableErrorEvents();
    _expCtx->setActiveChangeStreamEvent(Document{{"_id"sv, 42}});
    _expCtx->setActiveChangeStreamErrorSource(ChangeStreamErrorSource::kUserPipeline);
    _expCtx->setPendingChangeStreamResumeGap(Document{{"gap"sv, true}});

    auto throwing = make_intrusive<ThrowingStage>(_expCtx, ErrorCodes::ChangeStreamHistoryLost);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, throwing.get());

    auto result = converter->getNext();
    ASSERT_TRUE(result.isAdvanced());
    ASSERT_TRUE(result.getDocument()["gap"].getBool());
    ASSERT_FALSE(_expCtx->getActiveChangeStreamEvent());
    ASSERT_FALSE(_expCtx->getActiveChangeStreamErrorSource());
}

TEST_F(ChangeStreamConvertErrorsStageTest, DoesNotConvertNonConvertibleError) {
    enableErrorEvents();
    _expCtx->setActiveChangeStreamEvent(recordedIdentity(Value(Document{{"_id"sv, 42}})));

    // An interruption is never converted, even with a recorded identity.
    auto throwing = make_intrusive<ThrowingStage>(_expCtx, ErrorCodes::Interrupted);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, throwing.get());

    ASSERT_THROWS_CODE(converter->getNext(), AssertionException, ErrorCodes::Interrupted);
}

TEST_F(ChangeStreamConvertErrorsStageTest, DoesNotConvertTransientLookupFailure) {
    enableErrorEvents();
    // A lookup (pre-image, post-image or updateLookup) failed transiently on the event in flight:
    // the identity and the internal-pipeline source are set, as the lookup stage leaves them.
    _expCtx->setActiveChangeStreamEvent(recordedIdentity(Value(Document{{"_id"sv, 42}})));
    _expCtx->setActiveChangeStreamErrorSource(ChangeStreamErrorSource::kInternalPipeline);

    // The failure propagates so that a resume delivers the event, rather than being converted into
    // an error event that skips it.
    auto throwing = make_intrusive<ThrowingStage>(_expCtx, ErrorCodes::WriteConflict);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, throwing.get());

    ASSERT_THROWS_CODE(converter->getNext(), DBException, ErrorCodes::WriteConflict);
}

TEST(ChangeStreamConvertErrorsDocumentSourceTest, SerializesForExplain) {
    auto expCtx = make_intrusive<ExpressionContextForTest>();
    auto ds = DocumentSourceChangeStreamConvertErrors::create(expCtx);

    auto value = ds->doSerialize(
        query_shape::SerializationOptions{.verbosity = ExplainOptions::Verbosity::kQueryPlanner});

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({"$changeStream": {"stage": "$_internalChangeStreamConvertErrors"}})",
        value.getDocument().toBson());
}

TEST(ChangeStreamConvertErrorsDocumentSourceTest, SerializesForWire) {
    auto expCtx = make_intrusive<ExpressionContextForTest>();
    auto ds = DocumentSourceChangeStreamConvertErrors::create(expCtx);

    ASSERT_BSONOBJ_EQ(ds->doSerialize().getDocument().toBson(),
                      BSON("$_internalChangeStreamConvertErrors" << BSONObj()));
}

// The stage is injected internally by the change stream pipeline, so it must not affect the query
// shape of a change stream: shapifying omits it (returns missing), like the other internal
// change-stream stages.
TEST(ChangeStreamConvertErrorsDocumentSourceTest, EmptyForQueryShape) {
    auto expCtx = make_intrusive<ExpressionContextForTest>();
    auto ds = DocumentSourceChangeStreamConvertErrors::create(expCtx);

    ASSERT_BSONOBJ_EQ(ds->serialize().getDocument().toBson(),
                      BSON("$_internalChangeStreamConvertErrors" << BSONObj()));

    const auto shapifying = query_shape::SerializationOptions{
        .literalPolicy = query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue};
    ASSERT(ds->serialize(shapifying).missing());
}

// The stage must be the final stage of the pipeline: an error event is built there, above every
// user stage, and must never be observed by a user stage below it.
TEST(ChangeStreamConvertErrorsConstraintTest, MustBeFinalStage) {
    auto expCtx = make_intrusive<ExpressionContextForTest>();
    auto converter = DocumentSourceChangeStreamConvertErrors::create(expCtx);
    auto mock = DocumentSourceMock::createForTest({Document{}}, expCtx);

    // The stage is the final source: valid.
    ASSERT_DOES_NOT_THROW(Pipeline::create({mock, converter}, expCtx));

    // The stage placed below another stage: invalid.
    ASSERT_THROWS_CODE(Pipeline::create({converter, mock}, expCtx), AssertionException, 40601);
}

namespace {

// The identity of an invalidate event, as the check-invalidate stage records it: the token is
// both '_id' and the single-element sort key, and it carries the 'fromInvalidate' bit.
Document invalidateIdentity() {
    auto tokenData = ResumeTokenData(Timestamp(100, 1),
                                     ResumeTokenData::kDefaultTokenVersion,
                                     0,
                                     UUID::gen(),
                                     Value(Document{{"_id"sv, 1}}),
                                     ResumeTokenData::FromInvalidate::kFromInvalidate);
    return recordedIdentity(Value(ResumeToken(tokenData).toDocument()));
}

}  // namespace

// A failure on the invalidate is converted, and the stage reconstructs the invalidate for the
// next pull: the client must see the stream's end.
TEST_F(ChangeStreamConvertErrorsStageTest, ConvertedInvalidateIsDeliveredAfterTheErrorEvent) {
    enableErrorEvents();
    const auto identity = invalidateIdentity();
    _expCtx->setActiveChangeStreamEvent(identity);

    auto throwing = make_intrusive<ThrowingStage>(_expCtx, ErrorCodes::BadValue);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, throwing.get());

    // The failure converts, attributed to the invalidate event's token.
    auto errorResult = converter->getNext();
    ASSERT_TRUE(errorResult.isAdvanced());
    ASSERT_EQ(errorResult.getDocument()["operationType"].getString(), "error");
    ASSERT_EQ(errorResult.getDocument()["error"]["source"].getString(), "user-pipeline");

    // And the reconstructed invalidate follows on the next pull, without reading the source.
    // The error event is keyed just before it (the invalidate token with 'fromInvalidate' unset).
    auto invalidateResult = converter->getNext();
    ASSERT_TRUE(invalidateResult.isAdvanced());
    ASSERT_EQ(invalidateResult.getDocument()["operationType"].getString(), "invalidate");
    const auto invalidateToken = identity[DocumentSourceChangeStream::kIdField];
    auto errorTokenData = ResumeToken::parse(invalidateToken.getDocument()).getData();
    errorTokenData.fromInvalidate = ResumeTokenData::FromInvalidate::kNotFromInvalidate;
    ASSERT_VALUE_EQ(errorResult.getDocument()[DocumentSourceChangeStream::kIdField],
                    Value(ResumeToken(errorTokenData).toDocument()));
    ASSERT_VALUE_EQ(invalidateResult.getDocument()[DocumentSourceChangeStream::kIdField],
                    invalidateToken);
    ASSERT_TRUE(invalidateResult.getDocument()["error"].missing());
}

// A failure on an ordinary event is not followed by an invalidate: only invalidate-attributed
// error events regenerate one.
TEST_F(ChangeStreamConvertErrorsStageTest, ConvertedOrdinaryEventDoesNotRegenerateInvalidate) {
    enableErrorEvents();
    _expCtx->setActiveChangeStreamEvent(recordedIdentity(Value(Document{{"_id"sv, 42}})));

    auto throwing = make_intrusive<ThrowingStage>(_expCtx, ErrorCodes::BadValue);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, throwing.get());

    auto first = converter->getNext();
    ASSERT_TRUE(first.isAdvanced());
    ASSERT_EQ(first.getDocument()["operationType"].getString(), "error");

    // No invalidate was stashed behind it: the next pull reads the source again, and its failure
    // now finds no identity to convert (fail closed) rather than an invalidate event.
    ASSERT_THROWS_CODE(converter->getNext(), AssertionException, ErrorCodes::BadValue);
}

// A shard already regenerated its invalidate: don't send a second one from the router.
TEST_F(ChangeStreamConvertErrorsStageTest, ForwardedInvalidateAttributedErrorEventIsNotDuplicated) {
    enableErrorEvents();
    const auto token = invalidateIdentity()[DocumentSourceChangeStream::kIdField];
    auto forwarded = MutableDocument(Document{
        {DocumentSourceChangeStream::kIdField, token},
        {DocumentSourceChangeStream::kOperationTypeField, Value("error"sv)},
        {DocumentSourceChangeStream::kErrorField, Value(Document{{"source"sv, "user-pipeline"sv}})},
    });
    forwarded.metadata().setSortKey(token, /* isSingleElementKey = */ true);
    auto mock = exec::agg::MockStage::createForTest(
        std::deque<exec::agg::GetNextResult>{exec::agg::GetNextResult(forwarded.freeze())},
        _expCtx);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, mock.get());

    auto errorResult = converter->getNext();
    ASSERT_TRUE(errorResult.isAdvanced());
    ASSERT_EQ(errorResult.getDocument()["operationType"].getString(), "error");

    // No duplicate was stashed.
    ASSERT_FALSE(converter->getNext().isAdvanced());
}

// A bypassed error event was built on this node, so its invalidate is regenerated here.
TEST_F(ChangeStreamConvertErrorsStageTest, BypassedInvalidateAttributedErrorEventRegenerates) {
    enableErrorEvents();
    const auto token = invalidateIdentity()[DocumentSourceChangeStream::kIdField];
    auto errorEvent = MutableDocument(Document{
        {DocumentSourceChangeStream::kOperationTypeField, Value("error"sv)},
        {DocumentSourceChangeStream::kIdField, token},
    });
    errorEvent.metadata().setSortKey(token, /* isSingleElementKey = */ true);
    _expCtx->setPendingChangeStreamRouterErrorEvent(errorEvent.freeze());

    auto throwing =
        make_intrusive<ThrowingStage>(_expCtx, ErrorCodes::ChangeStreamErrorEventBypass);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, throwing.get());

    auto errorResult = converter->getNext();
    ASSERT_TRUE(errorResult.isAdvanced());
    ASSERT_EQ(errorResult.getDocument()["operationType"].getString(), "error");

    auto invalidateResult = converter->getNext();
    ASSERT_TRUE(invalidateResult.isAdvanced());
    ASSERT_EQ(invalidateResult.getDocument()["operationType"].getString(), "invalidate");
    ASSERT_VALUE_EQ(invalidateResult.getDocument()[DocumentSourceChangeStream::kIdField], token);
}

// A bypassed resume gap for a stream started after an invalidate carries the client's
// 'fromInvalidate' token, but it consumed no invalidate: it keeps its token and none follows it.
TEST_F(ChangeStreamConvertErrorsStageTest, BypassedResumeGapAfterInvalidateDoesNotRegenerate) {
    enableErrorEvents();
    const auto token = invalidateIdentity()[DocumentSourceChangeStream::kIdField];
    const auto tokenData = ResumeToken::parse(token.getDocument()).getData();
    _expCtx->setPendingChangeStreamRouterErrorEvent(change_stream::makeResumeGapEvent(
        tokenData, ErrorCodes::ChangeStreamHistoryLost, "history lost", Timestamp(200, 1)));

    auto throwing =
        make_intrusive<ThrowingStage>(_expCtx, ErrorCodes::ChangeStreamErrorEventBypass);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, throwing.get());

    auto gapResult = converter->getNext();
    ASSERT_TRUE(gapResult.isAdvanced());
    ASSERT_EQ(gapResult.getDocument()["operationType"].getString(), "error");
    ASSERT_EQ(gapResult.getDocument()["error"]["source"].getString(),
              toString(ChangeStreamErrorSource::kResumeGap));
    ASSERT_VALUE_EQ(gapResult.getDocument()[DocumentSourceChangeStream::kIdField], token);

    // The next pull reads the source again rather than delivering a stashed invalidate.
    _expCtx->setPendingChangeStreamRouterErrorEvent(Document{{"operationType"sv, "error"sv}});
    auto nextResult = converter->getNext();
    ASSERT_TRUE(nextResult.isAdvanced());
    ASSERT_EQ(nextResult.getDocument()["operationType"].getString(), "error");
}

// A user stage relabels the invalidate as an error and makes it oversized. The body is not trusted:
// the oversized error event is followed by the invalidate, so resuming from it cannot loop.
TEST_F(ChangeStreamConvertErrorsStageTest, OversizedRelabeledInvalidateRegeneratesInvalidate) {
    enableErrorEvents();
    const auto identity = invalidateIdentity();
    const auto token = identity[DocumentSourceChangeStream::kIdField];
    _expCtx->setActiveChangeStreamEvent(identity);

    // A single string this large is rejected, so split it.
    const std::string half(BSONObjMaxInternalSize / 2, 'x');
    MutableDocument relabeled(Document{
        {DocumentSourceChangeStream::kIdField, token},
        {DocumentSourceChangeStream::kOperationTypeField, Value("error"sv)},
        {"a"sv, half},
        {"b"sv, half},
    });
    relabeled.metadata().setSortKey(token, /* isSingleElementKey = */ true);
    auto mock = exec::agg::MockStage::createForTest(
        std::deque<exec::agg::GetNextResult>{exec::agg::GetNextResult(relabeled.freeze())},
        _expCtx);
    auto converter = makeConverter();
    exec::agg::MockStage::setSource_forTest(converter, mock.get());

    auto errorResult = converter->getNext();
    ASSERT_TRUE(errorResult.isAdvanced());
    ASSERT_EQ(errorResult.getDocument()["operationType"].getString(), "error");
    ASSERT_EQ(errorResult.getDocument()["error"]["source"].getString(),
              toString(ChangeStreamErrorSource::kOversizedEvent));

    auto invalidateResult = converter->getNext();
    ASSERT_TRUE(invalidateResult.isAdvanced());
    ASSERT_EQ(invalidateResult.getDocument()["operationType"].getString(), "invalidate");
    ASSERT_VALUE_EQ(invalidateResult.getDocument()[DocumentSourceChangeStream::kIdField], token);
}

}  // namespace
}  // namespace mongo
