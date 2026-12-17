// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/change_stream_error_events_resume_handler.h"

#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/change_stream_start_after_invalidate_info.h"
#include "mongo/logv2/log.h"
#include "mongo/s/query/exec/merge_cursors_stage.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <utility>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo::exec::agg {

namespace {
// The handler converts recoverable failures into error events for the event in flight. A tassert
// raises an ordinary exception which that conversion cannot tell apart, so it would be turned into
// a resumable error event. When an internal check fails, clear the in-flight identity first,
// leaving the conversion nothing to build an event from, so the tassert fails the operation. Use
// as 'tassert(id, msg, skipErrorEventOnFailure(expCtx, condition))'.
bool skipErrorEventOnFailure(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                             bool condition) {
    if (!condition) {
        change_stream::clearActiveErrorState(expCtx);
    }
    return condition;
}
}  // namespace

ChangeStreamErrorEventsResumeHandler::ChangeStreamErrorEventsResumeHandler(
    boost::intrusive_ptr<ExpressionContext> expCtx, ResumeTokenData tokenFromClient)
    : _expCtx(std::move(expCtx)),
      _tokenFromClient(std::move(tokenFromClient)),
      _shouldRecordEventIdentity(_expCtx->getInRouter()),
      _hasSeenResumeToken(ResumeToken::isHighWaterMarkToken(_tokenFromClient)) {}

GetNextResult ChangeStreamErrorEventsResumeHandler::getNext(
    Stage& source, HighWaterMarkGetter getHighWaterMarkClusterTime) {
    // On a router, the previous event has been returned already: drop its identity, so that a
    // failure on this pull is never attributed to it.
    if (_shouldRecordEventIdentity) {
        change_stream::clearActiveErrorState(_expCtx);
    }
    if (!_mergeStage) {
        _mergeStage = _findMergeStage(source);
    }
    auto result = _next(source, getHighWaterMarkClusterTime);
    // An error event (or gap) this handler built is now delivered to the stages above (bypassed
    // past them on a router): count it. Events swallowed while positioning cleared the flag
    // instead, and an event merely forwarded from a shard is counted where it was built.
    if (auto converted = std::exchange(_pendingConvertedError, boost::none);
        converted && result.isAdvanced()) {
        change_stream::countConvertedErrorEvent(*converted);
    }
    _recordIdentityOrBypass(result);
    return result;
}

GetNextResult ChangeStreamErrorEventsResumeHandler::_next(
    Stage& source, HighWaterMarkGetter getHighWaterMarkClusterTime) {
    // Deliver the event a gap displaced in the gap's place; emitting it empties the slot.
    if (_inputDisplacedByGap) {
        return _emitDisplacedEvent();
    }

    // Past the resume point, deliver what follows it.
    if (_resumeStatus == ResumeStatus::kSurpassedToken) {
        _releaseUndoMode();
        auto next = source.getNext();
        // Swallow the requeued copy of the displaced event if it is next; it may never come back.
        if (_pendingSwallowToken && next.isAdvanced()) {
            const auto pending = *std::exchange(_pendingSwallowToken, boost::none);
            const auto& metadata = next.getDocument().metadata();
            if (metadata.hasSortKey() &&
                ResumeToken::parse(metadata.getSortKey().getDocument().toBson())
                    .getData()
                    .compareStreamPosition(pending)
                    .sameEventIdentifier) {
                next = source.getNext();
            }
        }
        return next;
    }

    // Positioning: swallow the events up to the resume point, answering failures and an absent
    // token with gap events, until one is forwarded.
    _acquireUndoMode();
    for (;;) {
        auto input = _tryGetNext(source);
        switch (_classifyPositioningStep(input)) {
            case Action::kSwallow:
                // A swallowed event is not delivered: an error event built for it is not
                // counted.
                _pendingConvertedError = boost::none;
                continue;
            case Action::kForward:
                return input;
            case Action::kEmitFilteredTokenGap:
                return _emitFilteredTokenGap(std::move(input));
            case Action::kEmitFilteredTokenGapAtEof:
                return _emitFilteredTokenGapAtEof(std::move(input), getHighWaterMarkClusterTime);
            case Action::kDeliverPastToken:
                return _deliverPastToken(std::move(input));
        }
    }
}

ChangeStreamErrorEventsResumeHandler::Action
ChangeStreamErrorEventsResumeHandler::_classifyPositioningStep(GetNextResult& input) {
    // Position an error event against the client's token before the comparison below.
    if (input.isAdvanced() && change_stream::isErrorEvent(input.getDocument())) {
        const auto& errorEvent = input.getDocument();

        // Every error event this server builds carries a sort key; this is defensive, as in the
        // check-resumability stage. An error event without one cannot be positioned, so forward
        // it, leaving the state of the client's token unchanged.
        if (!errorEvent.metadata().hasSortKey()) {
            return Action::kForward;
        }

        // A gap for the client's token accounts for it. Forward every one: each shard sends
        // its own, and the router does not deduplicate them. It is still positioned against
        // the token like any other event, so the resume status reflects it.
        if (ChangeStreamCheckResumabilityStage::isResumeGapForClientToken(errorEvent,
                                                                          _tokenFromClient)) {
            _hasSeenResumeToken = true;
            _compareAgainstClientToken(errorEvent);
            return Action::kForward;
        }
    }

    // No more results: a pause returns as-is; an EOF cannot have surpassed the token on this
    // iteration. A quiet stream needs the scan's high water mark to conclude that the resume
    // point is absent - the filter may simply match nothing for a long time.
    if (!input.isAdvanced()) {
        tassert(13924605,
                "expecting _resumeStatus to be != kSurpassedToken",
                skipErrorEventOnFailure(_expCtx, _resumeStatus != ResumeStatus::kSurpassedToken));

        if (!input.isEOF()) {
            return Action::kForward;
        }
        return Action::kEmitFilteredTokenGapAtEof;
    }

    _compareAgainstClientToken(input.getDocument());

    if (_resumeStatus == ResumeStatus::kCheckNextDoc) {
        // The event precedes the token; swallow it.
        return Action::kSwallow;
    }

    if (_resumeStatus == ResumeStatus::kNeedsSplit) {
        // An error event is never split, so the fragments the token names cannot be
        // regenerated from it.
        if (change_stream::isErrorEvent(input.getDocument())) {
            ChangeStreamCheckResumabilityStage::failClosedOnUnsplitErrorEvent(_tokenFromClient);
        }
        // The unsplit event is swallowed here; the fragments the split stage regenerates from it
        // are positioned next.
        return Action::kSwallow;
    }

    // A high-water-mark start names no event, so there is no token to find: an error event at
    // the start point is not the token, and is forwarded rather than swallowed.
    if (change_stream::isErrorEvent(input.getDocument()) &&
        ResumeToken::isHighWaterMarkToken(_tokenFromClient)) {
        _resumeStatus = ResumeStatus::kSurpassedToken;
        return Action::kForward;
    }

    // The fragments of the token's event surpass the token, but they ARE its event - swallow
    // them and treat the token as seen.
    if (_resumeStatus == ResumeStatus::kSurpassedToken &&
        _isFragmentOfClientTokenEvent(input.getDocument())) {
        _hasSeenResumeToken = true;
        _resumeStatus = ResumeStatus::kCheckNextDoc;
        return Action::kSwallow;
    }

    // When we reach here, we have either found the resume token or surpassed it.
    tassert(13924606,
            "expecting _resumeStatus to be != kCheckNextDoc",
            skipErrorEventOnFailure(_expCtx, _resumeStatus != ResumeStatus::kCheckNextDoc));

    // 1..N identical tokens may be seen before surpassing; only kFoundToken accounts for the
    // resume point.
    _hasSeenResumeToken |= (_resumeStatus == ResumeStatus::kFoundToken);

    // The token's own invalidate means its event existed, even if it was filtered out.
    _hasSeenResumeToken |= (_resumeStatus == ResumeStatus::kSurpassedToken &&
                            _isInvalidateOfClientTokenEvent(input.getDocument()));

    if (_resumeStatus != ResumeStatus::kSurpassedToken) {
        // The token's event itself is swallowed: it accounts for the resume point.
        return Action::kSwallow;
    }

    // The stream passed the token. If no gap accounts for it yet, report one in this event's
    // place instead of failing. A history-lost gap is reported by the check-resumability stage
    // below, so reaching here unaccounted means the token was filtered out.
    if (!_hasSeenResumeToken) {
        return Action::kEmitFilteredTokenGap;
    }

    // The token was seen.
    return Action::kDeliverPastToken;
}

void ChangeStreamErrorEventsResumeHandler::_compareAgainstClientToken(const Document& event) {
    // The comparison can fail on a malformed token or an internal check: never convert that into
    // an error event for the event in flight.
    try {
        _resumeStatus = ChangeStreamCheckResumabilityStage::compareAgainstClientResumeToken(
            event,
            _tokenFromClient,
            ChangeStreamCheckResumabilityStage::isBackfillingScan(_expCtx));
    } catch (...) {
        change_stream::clearActiveErrorState(_expCtx);
        throw;
    }
}

bool ChangeStreamErrorEventsResumeHandler::_isFragmentOfClientTokenEvent(
    const Document& event) const {
    if (_tokenFromClient.fragmentNum || !event.metadata().hasSortKey()) {
        return false;
    }
    auto eventToken =
        ResumeToken::parse(event.metadata().getSortKey().getDocument().toBson()).getData();
    if (!eventToken.fragmentNum) {
        return false;
    }
    eventToken.fragmentNum = boost::none;
    eventToken.version = _tokenFromClient.version;
    return eventToken == _tokenFromClient;
}

bool ChangeStreamErrorEventsResumeHandler::_isInvalidateOfClientTokenEvent(
    const Document& event) const {
    if (_tokenFromClient.fromInvalidate == ResumeTokenData::FromInvalidate::kFromInvalidate ||
        !event.metadata().hasSortKey()) {
        return false;
    }
    auto eventToken =
        ResumeToken::parse(event.metadata().getSortKey().getDocument().toBson()).getData();
    if (eventToken.fromInvalidate != ResumeTokenData::FromInvalidate::kFromInvalidate) {
        return false;
    }
    eventToken.fromInvalidate = ResumeTokenData::FromInvalidate::kNotFromInvalidate;
    eventToken.version = _tokenFromClient.version;
    return eventToken == _tokenFromClient;
}

GetNextResult ChangeStreamErrorEventsResumeHandler::_tryGetNext(Stage& source) {
    try {
        return source.getNext();
    } catch (const ExceptionFor<ErrorCodes::ChangeStreamStartAfterInvalidate>& ex) {
        // Internal checks must fail closed, not become error events.
        change_stream::clearActiveErrorState(_expCtx);

        const auto extraInfo = ex.extraInfo<ChangeStreamStartAfterInvalidateInfo>();
        tassert(13924608, "Missing ChangeStreamStartAfterInvalidationInfo on exception", extraInfo);

        DocumentSource::GetNextResult nextInput =
            Document::fromBsonWithMetaData(extraInfo->getStartAfterInvalidateEvent());

        _resumeStatus = ChangeStreamCheckResumabilityStage::compareAgainstClientResumeToken(
            nextInput.getDocument(), _tokenFromClient);

        // This exception should always contain the client-provided resume token.
        tassert(13924609,
                "Client resume token did not match with the resume token on the invalidate event",
                _resumeStatus == ResumeStatus::kFoundToken);

        return nextInput;
    } catch (const ExceptionFor<ErrorCodes::ChangeStreamHistoryLost>&) {
        // Without a stashed gap this is not our signal, and it propagates: the conversion
        // stage above fails closed for want of a recorded identity.
        auto gap = _expCtx->releasePendingChangeStreamResumeGap();
        if (!gap) {
            throw;
        }
        // The gap's boundary is the stream's new position: the events between the pruned resume
        // point and the boundary are gone, so the merger's high water mark moves to the boundary,
        // and reading (and any subsequent resume) continues from there instead of from the
        // cursors' stale positions.
        if (_mergeStage && gap->metadata().hasChangeStreamResumeGapTimestamp()) {
            _mergeStage->setHighWaterMark(ResumeToken::makeHighWaterMarkToken(
                                              gap->metadata().getChangeStreamResumeGapTimestamp(),
                                              ResumeTokenData::kDefaultTokenVersion)
                                              .toDocument()
                                              .toBson());
        }
        // The gap is delivered at once: count it when 'getNext()' returns it.
        _pendingConvertedError = change_stream::ChangeStreamConvertedError::kHistoryLost;
        return std::move(*gap);
    } catch (const DBException& ex) {
        // A recoverable failure from below: build the error event, labelled by the source
        // the producer set; rethrows when it is not convertible.
        auto errorEvent = change_stream::tryBuildErrorEvent(ex, _expCtx);
        if (!errorEvent) {
            throw;
        }
        // Count the event when 'getNext()' returns it: it may still be swallowed while
        // positioning (at or before the client's token), and a swallowed event is not counted.
        _pendingConvertedError = change_stream::activeConvertedError(*_expCtx);
        // Drop the recorded identity, so the next pull's failure is never built from it again.
        change_stream::clearActiveErrorState(_expCtx);
        return std::move(*errorEvent);
    }
}

void ChangeStreamErrorEventsResumeHandler::_acquireUndoMode() {
    if (_undoModeResolved) {
        return;
    }
    _undoModeResolved = true;

    // A high-water-mark start names no event, so it never builds a filtered-token gap.
    if (_hasSeenResumeToken || !_mergeStage) {
        return;
    }
    _mergeStage->enableUndoNextMode();
    _undoModeHeld = true;
}

MergeCursorsStage* ChangeStreamErrorEventsResumeHandler::_findMergeStage(Stage& source) {
    if (auto* merge = dynamic_cast<MergeCursorsStage*>(&source)) {
        return merge;
    }
    MergeCursorsStage* merge = nullptr;
    source.forEachSourceStage([&](Stage& stage) {
        merge = dynamic_cast<MergeCursorsStage*>(&stage);
        return !merge;
    });
    return merge;
}

void ChangeStreamErrorEventsResumeHandler::_releaseUndoMode() {
    if (_undoModeHeld) {
        _mergeStage->disableUndoNextMode();
        _undoModeHeld = false;
    }
}

Document ChangeStreamErrorEventsResumeHandler::_makeFilteredTokenGap(Timestamp skippedTo) {
    // The gap is built from an event which surpassed the token, which may share its cluster time,
    // or from a high water mark strictly past it.
    tassert(13924610,
            "expecting the filtered-token gap to end at or after the resume point",
            skipErrorEventOnFailure(_expCtx, skippedTo >= _tokenFromClient.clusterTime));
    LOGV2_DEBUG(13732500,
                3,
                "Change stream filtered-token gap built",
                "resumeTimestamp"_attr = _tokenFromClient.clusterTime,
                "surpassedTimestamp"_attr = skippedTo);
    _hasSeenResumeToken = true;
    // Whatever identity is recorded belongs to another event, not the gap: drop it, so that a
    // failure on the gap is never reported with that event's resume token.
    change_stream::clearActiveErrorState(_expCtx);
    // The gap is counted when 'getNext()' returns it.
    _pendingConvertedError = change_stream::ChangeStreamConvertedError::kResumedTokenFilteredOut;
    return change_stream::makeResumeGapEvent(_tokenFromClient,
                                             ErrorCodes::ChangeStreamResumedTokenFilteredOut,
                                             "the resume token was filtered out of the stream",
                                             skippedTo);
}

GetNextResult ChangeStreamErrorEventsResumeHandler::_emitFilteredTokenGap(GetNextResult&& input) {
    // The event was positioned against the client's token, so it carries a sort key.
    auto inputToken =
        ResumeToken::parse(input.getDocument().metadata().getSortKey().getDocument().toBson())
            .getData();
    // Whether 'input' is an error event built here, before the gap takes over the pending count.
    auto inputConvertedError = _pendingConvertedError;
    auto gap = _makeFilteredTokenGap(inputToken.clusterTime);

    // On a router, requeue the event and hold it: the replay cannot rebuild an endOfTransaction.
    if (_undoModeHeld) {
        _mergeStage->undoNext();
        _releaseUndoMode();
        _pendingSwallowToken = std::move(inputToken);
    }
    _inputDisplacedByGap = std::move(input);
    _displacedInputConvertedError = inputConvertedError;
    return gap;
}

GetNextResult ChangeStreamErrorEventsResumeHandler::_emitFilteredTokenGapAtEof(
    GetNextResult&& input, HighWaterMarkGetter getHighWaterMarkClusterTime) {
    // The token can only be concluded absent once the high water mark has moved strictly beyond
    // it: events at the high water mark's cluster time may still be in flight.
    if (_hasSeenResumeToken) {
        return std::move(input);
    }
    const auto highWaterMarkClusterTime = getHighWaterMarkClusterTime();
    if (!highWaterMarkClusterTime || *highWaterMarkClusterTime <= _tokenFromClient.clusterTime) {
        return std::move(input);
    }
    // Building the gap ends positioning: end the undo use with it.
    _releaseUndoMode();
    return _makeFilteredTokenGap(*highWaterMarkClusterTime);
}

GetNextResult ChangeStreamErrorEventsResumeHandler::_emitDisplacedEvent() {
    auto input = std::move(*_inputDisplacedByGap);
    _inputDisplacedByGap = boost::none;

    // An error event this handler built is counted when 'getNext()' returns it, now that its
    // delivery follows the gap. A forwarded or ordinary event is not.
    _pendingConvertedError = std::exchange(_displacedInputConvertedError, boost::none);

    // Only the event which surpassed the resume point is ever set aside, so it is an advanced
    // result.
    tassert(13924602,
            "Expected the input displaced by a resume gap to be an event",
            skipErrorEventOnFailure(_expCtx, input.isAdvanced()));

    // The gap cleared the event's identity, so record it again for failures in the stages above.
    // An event without a resume token sort key cannot be described by an error event, so no
    // identity is kept for it.
    const auto& doc = input.getDocument();
    const auto& metadata = doc.metadata();
    if (metadata.hasSortKey() && metadata.isSingleElementKey() &&
        metadata.getSortKey().getType() == BSONType::object) {
        change_stream::recordActiveEventIdentity(_expCtx, doc);
    } else {
        change_stream::clearActiveErrorState(_expCtx);
    }
    // The gap's batch ended at the client's token: raise the merger's mark onto this event, which
    // the gap's boundary licenses.
    if (_mergeStage && metadata.hasSortKey()) {
        _mergeStage->setHighWaterMark(metadata.getSortKey().getDocument().toBson());
    }
    return input;
}

GetNextResult ChangeStreamErrorEventsResumeHandler::_deliverPastToken(GetNextResult&& input) {
    tassert(13924607,
            "expecting to have surpassed the resume token",
            skipErrorEventOnFailure(
                _expCtx, _hasSeenResumeToken && _resumeStatus == ResumeStatus::kSurpassedToken));
    _releaseUndoMode();
    return std::move(input);
}

void ChangeStreamErrorEventsResumeHandler::_recordIdentityOrBypass(const GetNextResult& result) {
    if (!_shouldRecordEventIdentity || !result.isAdvanced()) {
        return;
    }
    if (!change_stream::isErrorEvent(result.getDocument())) {
        change_stream::recordActiveEventIdentity(_expCtx, result.getDocument());
        return;
    }

    // An error event must not flow through the user stages - a $match could drop it, a
    // reshaping stage would mangle it. Stash it and throw past them: the converting stage at
    // the top of the pipeline unstashes and returns it to the client.
    _expCtx->setPendingChangeStreamRouterErrorEvent(result.getDocument());
    uasserted(ErrorCodes::ChangeStreamErrorEventBypass, "change stream error event bypass");
}

}  // namespace mongo::exec::agg
