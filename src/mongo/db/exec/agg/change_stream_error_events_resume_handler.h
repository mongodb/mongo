// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/timestamp.h"
#include "mongo/db/exec/agg/change_stream_check_resumability_stage.h"
#include "mongo/db/exec/agg/stage.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/util/functional.h"
#include "mongo/util/modules.h"

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo::exec::agg {

class MergeCursorsStage;

/**
 * Resolves the client's resume token for a change stream opted in to 'showErrorsAsEvents', on
 * behalf of 'ChangeStreamEnsureResumeTokenPresentStage'. Besides swallowing the events up to the
 * token, it positions error events against the token, reports a gap event when the token is absent
 * instead of failing the stream, and on a router records the identity of returned events and
 * throws error events past the user stages.
 *
 * The handler is a state machine: positioning resolves the resume point (swallowing the events up
 * to it, and answering failures and an absent token with gap events), then the event a gap
 * displaced is delivered (a single node holds it; a router's merger takes it back instead), then
 * what follows the resume point is passed through.
 */
class ChangeStreamErrorEventsResumeHandler {
public:
    // Reads the high water mark of the scan underlying the stage. Called lazily: only on EOF while
    // the resume point is still unaccounted for, as walking the source chain is not free.
    using HighWaterMarkGetter = function_ref<boost::optional<Timestamp>()>;

    ChangeStreamErrorEventsResumeHandler(boost::intrusive_ptr<ExpressionContext> expCtx,
                                         ResumeTokenData tokenFromClient);

    /**
     * Returns the next result for the stage, pulling from 'source'.
     */
    GetNextResult getNext(Stage& source, HighWaterMarkGetter getHighWaterMarkClusterTime);

private:
    using ResumeStatus = ChangeStreamCheckResumabilityStage::ResumeStatus;

    // What to do with the result one positioning step pulled.
    enum class Action {
        kSwallow,                    // precedes the resume point (or is the token's event, or a
                                     // fragment of it)
        kForward,                    // deliver it as-is
        kEmitFilteredTokenGap,       // report the token as filtered out, in the surpassed event's
                                     // place
        kEmitFilteredTokenGapAtEof,  // quiet stream - report the gap if the high water mark proves
                                     // the token absent
        kDeliverPastToken,           // deliver it and go steady
    };

    // One step of the state machine; 'getNext()' adds the router's identity recording and bypass.
    GetNextResult _next(Stage& source, HighWaterMarkGetter getHighWaterMarkClusterTime);

    // Decides what to do with the result one positioning step pulled, and records the machine's
    // progress on it.
    Action _classifyPositioningStep(GetNextResult& input);

    // Records in '_resumeStatus' whether 'event' sorts before, equal to or after the client's
    // token.
    void _compareAgainstClientToken(const Document& event);

    bool _isFragmentOfClientTokenEvent(const Document& event) const;

    // Pulls the next result while positioning: releases the history-lost gap the
    // check-resumability stage below signalled, translates the 'startAfter' invalidate signal into
    // its event, and converts a recoverable failure into an error event to be positioned.
    GetNextResult _tryGetNext(Stage& source);

    // On a router, takes a use of the undo mode of the merger below, which a filtered-token gap
    // needs to put the event it displaced back into the merger. Only a stream resuming from an
    // event can need such a gap, and the merger must be in undo mode before it hands that event
    // over, so this runs on the first positioning pull.
    void _acquireUndoMode();
    void _releaseUndoMode();

    // Finds the merger stage below 'source', or returns null when there is none.
    static MergeCursorsStage* _findMergeStage(Stage& source);

    // Builds the gap which reports the client's token as filtered out of the stream, with
    // 'skippedTo' as the end of the skipped range.
    Document _makeFilteredTokenGap(Timestamp skippedTo);

    // Reports the client's token as filtered out with a gap built in place of the event which
    // surpassed it; the event is displaced, and is delivered after the gap.
    GetNextResult _emitFilteredTokenGap(GetNextResult&& input);

    // Reports the client's token as filtered out on a stream which has run quiet, if the high
    // water mark proves the token's absence; forwards the EOF otherwise.
    GetNextResult _emitFilteredTokenGapAtEof(GetNextResult&& input,
                                             HighWaterMarkGetter getHighWaterMarkClusterTime);

    // Delivers the event a gap displaced, after recording its identity again so that a failure
    // in the stages above is attributed to it.
    GetNextResult _emitDisplacedEvent();

    // Delivers the first event past an accounted resume point and moves the machine to its
    // steady state.
    GetNextResult _deliverPastToken(GetNextResult&& input);

    /**
     * On a router, records the identity of an ordinary event on the ExpressionContext. An error
     * event is instead stashed on the ExpressionContext and thrown as
     * 'ChangeStreamErrorEventBypass' past the user stages, for the converting stage at the top of
     * the pipeline to catch and return to the client.
     */
    void _recordIdentityOrBypass(const GetNextResult& result);

    const boost::intrusive_ptr<ExpressionContext> _expCtx;

    // The client's resume token: the event the stream is positioned at - or, for a
    // high-water-mark start, the time it is positioned at.
    const ResumeTokenData _tokenFromClient;

    // Router only: whether the handler must record event identities and throw error events past
    // the user stages (no transform stage runs below the stage on a router).
    const bool _shouldRecordEventIdentity;

    // Where the latest event compared against the token sits relative to it.
    ResumeStatus _resumeStatus = ResumeStatus::kCheckNextDoc;

    // Whether the client's token has been seen. A gap which names the token counts as seeing it,
    // as does a high-water-mark start, which names no event to find. '_resumeStatus' only says
    // where the latest compared event sits relative to the token, and a gap resolves the token
    // without any event matching it. At most one gap is built per stream.
    bool _hasSeenResumeToken;

    // The event a gap displaced; delivered first on the next call.
    boost::optional<GetNextResult> _inputDisplacedByGap;

    // Whether '_acquireUndoMode()' has run.
    bool _undoModeResolved = false;

    // The merger stage below the stage on a router; null until first found.
    MergeCursorsStage* _mergeStage = nullptr;

    // Whether this handler holds the merger's undo mode (see '_acquireUndoMode()').
    bool _undoModeHeld = false;
};

}  // namespace mongo::exec::agg
