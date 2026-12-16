// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/change_stream_convert_errors_stage.h"

#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/pipeline/change_stream_error_source.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/document_source_change_stream.h"
#include "mongo/db/pipeline/document_source_change_stream_convert_errors.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/scopeguard.h"

#include <string_view>
#include <utility>

namespace mongo {

boost::intrusive_ptr<exec::agg::Stage> documentSourceChangeStreamConvertErrorsToStageFn(
    const boost::intrusive_ptr<DocumentSource>& documentSource) {
    auto* convertErrorsDS =
        dynamic_cast<DocumentSourceChangeStreamConvertErrors*>(documentSource.get());

    tassert(13731901, "expected 'DocumentSourceChangeStreamConvertErrors' type", convertErrorsDS);

    return make_intrusive<exec::agg::ChangeStreamConvertErrorsStage>(convertErrorsDS->kStageName,
                                                                     convertErrorsDS->getExpCtx());
}

namespace exec::agg {

REGISTER_AGG_STAGE_MAPPING(_internalChangeStreamConvertErrors,
                           DocumentSourceChangeStreamConvertErrors::id,
                           documentSourceChangeStreamConvertErrorsToStageFn)

namespace {

// Invalidate tokens come from the server-set sort key: user stages can rewrite the event body,
// but not its metadata.
boost::optional<ResumeTokenData> invalidateTokenFromSortKey(const Document& event) {
    const auto& metadata = event.metadata();
    if (!metadata.hasSortKey() || !metadata.isSingleElementKey() ||
        metadata.getSortKey().getType() != BSONType::object) {
        return boost::none;
    }
    const auto sortKey = metadata.getSortKey().getDocument();
    if (sortKey[ResumeToken::kDataFieldName].getType() != BSONType::string) {
        return boost::none;
    }
    auto token = ResumeToken::parse(sortKey).getData();
    if (token.fromInvalidate != ResumeTokenData::FromInvalidate::kFromInvalidate) {
        return boost::none;
    }
    return token;
}

// Bypassed events skip the user stages, so their body can be trusted.
bool isResumeGap(const Document& event) {
    const Value source = event[DocumentSourceChangeStream::kErrorField]
                              [DocumentSourceChangeStream::kErrorSourceField];
    return source.getType() == BSONType::string &&
        source.getStringData() == toString(ChangeStreamErrorSource::kResumeGap);
}

}  // namespace

GetNextResult ChangeStreamConvertErrorsStage::doGetNext() {
    // Clear the in-flight identity on every exit path -- after serialization on the success
    // path, so the oversized-event rebuild can still use it.
    ScopeGuard clearErrorState{[&] {
        change_stream::clearActiveErrorState(pExpCtx);
    }};

    // Deliver a stashed invalidate first: a converted failure consumed its delivery.
    if (_pendingInvalidateEvent) {
        auto invalidate = std::move(*_pendingInvalidateEvent);
        _pendingInvalidateEvent = boost::none;
        return GetNextResult{change_stream::makeExecutorReadyChangeStreamEvent(
            change_stream::serializeChangeStreamEventForExecutor(std::move(invalidate), pExpCtx))};
    }

    // Regenerate only for error events built here: forwarded ones were already regenerated below.
    boost::optional<ResumeTokenData> consumedInvalidateToken;
    boost::optional<Document> consumedInvalidateSource;
    auto captureConsumedInvalidate = [&](const Document& source) {
        if (auto token = invalidateTokenFromSortKey(source)) {
            consumedInvalidateToken = *token;
            consumedInvalidateSource = source;
        }
    };

    // Gather the document to return: a normal change event, or an error event converted from a
    // recoverable failure raised by the stages below. A non-advanced source result is carried out
    // separately, since it is not an event to serialize.
    boost::optional<GetNextResult> nonAdvancedResult;
    bool isDeliveredEvent = false;
    // The counter for an error event built here, counted only once it serializes within the size
    // limit.
    boost::optional<change_stream::ChangeStreamConvertedError> convertedError;
    auto event = [&]() -> boost::optional<Document> {
        try {
            auto nextResult = pSource->getNext();
            while (nextResult.isPaused()) {
                nextResult = pSource->getNext();
            }
            if (!nextResult.isAdvanced()) {
                nonAdvancedResult = std::move(nextResult);
                return boost::none;
            }
            isDeliveredEvent = true;
            return nextResult.releaseDocument();
        } catch (const ExceptionFor<ErrorCodes::ChangeStreamErrorEventBypass>&) {
            // An operationType:"error" event was thrown past the user stages that could not be
            // pushed to the shards; return it directly, preserving its sort-key metadata.
            auto stashed = pExpCtx->releasePendingChangeStreamRouterErrorEvent();
            tassert(13731902,
                    "change stream error event bypass without a stashed event",
                    stashed.has_value());
            // A resume gap carries the client's token, not a consumed invalidate.
            if (!isResumeGap(*stashed)) {
                captureConsumedInvalidate(*stashed);
            }
            return std::move(*stashed);
        } catch (const DBException& ex) {
            // A resume gap detected below the user stages: materialize it here, above them. Only
            // the gap signal itself releases it: the gap must not mask an unrelated failure that
            // raced in ahead of it.
            if (ex.code() == ErrorCodes::ChangeStreamHistoryLost) {
                if (auto gap = pExpCtx->releasePendingChangeStreamResumeGap()) {
                    convertedError = change_stream::ChangeStreamConvertedError::kHistoryLost;
                    return std::move(*gap);
                }
            }

            // A recoverable failure from below: build the error event here, above the user stages,
            // labelled by the source the producer set. Otherwise let the failure propagate: the
            // guard above clears the recorded identity/source on the way out.
            auto errorEvent = change_stream::tryBuildErrorEvent(ex, pExpCtx);
            if (!errorEvent) {
                throw;
            }
            // The recorded identity predates the user stages.
            if (const auto& active = pExpCtx->getActiveChangeStreamEvent()) {
                captureConsumedInvalidate(*active);
            }
            convertedError = change_stream::activeConvertedError(*pExpCtx);
            return std::move(*errorEvent);
        }
    }();
    if (nonAdvancedResult) {
        return std::move(*nonAdvancedResult);
    }
    tassert(13731903, "expected an event after the conversion branches", event.has_value());

    // Key the error event before the invalidate, so resuming from it still yields the invalidate.
    if (consumedInvalidateToken) {
        *event = change_stream::withPreInvalidateResumeToken(*event);
    }

    // If the event turns out oversized, rebuild its invalidate from the pre-user-stage snapshot.
    boost::optional<Document> oversizedInvalidateSource;
    if (!consumedInvalidateToken && isDeliveredEvent) {
        const auto& active = pExpCtx->getActiveChangeStreamEvent();
        if (active) {
            oversizedInvalidateSource = *active;
        } else if (!change_stream::isErrorEvent(*event)) {
            oversizedInvalidateSource = *event;
        }
    }

    // Any other branch produced an error event: flag it so it is never re-wrapped.
    if (!isDeliveredEvent) {
        pExpCtx->markActiveChangeStreamEventAsErrorEvent();
    }

    // Serialize through the same helper the plan executor uses, then hand back a Document backed by
    // that BSON so the executor's own serialization is a cached no-op. All BSON-size handling
    // (including the 'changeStreams.largeEventsFailed' metric) lives in that helper. The in-flight
    // identity is preserved until the guard at the top of this method runs (i.e. after
    // serialization), so the oversized-event path can rebuild the error event from the pre-user
    // stage snapshot, then it is cleared so a later failure is never attributed to this (now
    // delivered) event.
    auto ready = change_stream::makeExecutorReadyChangeStreamEvent(
        change_stream::serializeChangeStreamEventForExecutor(std::move(*event), pExpCtx));
    // A gap for the client's token carries that token and is delivered.
    if (convertedError &&
        (*convertedError == change_stream::ChangeStreamConvertedError::kHistoryLost ||
         !change_stream::isClientResumeToken(ready, *pExpCtx))) {
        change_stream::countConvertedErrorEvent(*convertedError);
    }

    // The conversion keys the error event before the invalidate; an unconverted invalidate keeps
    // its token.
    if (oversizedInvalidateSource && !invalidateTokenFromSortKey(ready)) {
        captureConsumedInvalidate(*oversizedInvalidateSource);
    }

    if (consumedInvalidateToken && consumedInvalidateSource) {
        _pendingInvalidateEvent =
            change_stream::makeInvalidateEvent(*consumedInvalidateToken, *consumedInvalidateSource);
    }

    return GetNextResult{std::move(ready)};
}

}  // namespace exec::agg
}  // namespace mongo
