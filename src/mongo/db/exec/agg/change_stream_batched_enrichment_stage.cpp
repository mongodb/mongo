// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/change_stream_batched_enrichment_stage.h"

#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/util/assert_util.h"

namespace mongo::exec::agg {

ChangeStreamBatchedEnrichmentStage::ChangeStreamBatchedEnrichmentStage(
    std::string_view stageName,
    const boost::intrusive_ptr<ExpressionContext>& pExpCtx,
    Limits limits,
    BatchedEnrichmentStatsRecorder batchStatsRecorder)
    : BatchedEnrichmentStage(stageName, pExpCtx, std::move(limits), std::move(batchStatsRecorder)),
      _showErrorsAsEvents(change_stream::changeStreamShowsErrorsAsEvents(pExpCtx)) {}

void ChangeStreamBatchedEnrichmentStage::aboutToEnrichEvent(const Document& event) {
    // A failure in enrich() (or below) must be attributed to this event.
    if (_showErrorsAsEvents) {
        change_stream::recordActiveEventIdentity(pExpCtx, event);
    }
}

void ChangeStreamBatchedEnrichmentStage::aboutToEmitEvent(const Document& event) {
    // The top conversion stage clears the identity slot after every delivered result, and events
    // may be held in the output buffer across calls: re-record so a failure on this event
    // converts with its own resume token.
    if (_showErrorsAsEvents) {
        change_stream::recordActiveEventIdentity(pExpCtx, event);
    }
}

void ChangeStreamBatchedEnrichmentStage::stashErrorState(DeferredExceptionKind kind) {
    auto& stash = errorStateFor(kind);
    stash.active = true;
    stash.identity = pExpCtx->getActiveChangeStreamEvent();
    stash.source = pExpCtx->getActiveChangeStreamErrorSource();
    pExpCtx->clearActiveChangeStreamErrorSource();
}

bool ChangeStreamBatchedEnrichmentStage::shouldDeferUpstreamException(const DBException& ex,
                                                                      bool hasBufferedInput) {
    // Nothing buffered ahead: surfacing now is already in stream order.
    if (!hasBufferedInput || !_showErrorsAsEvents ||
        !change_stream::isConvertibleChangeStreamError(ex.code())) {
        return false;
    }
    stashErrorState(DeferredExceptionKind::kUpstream);
    return true;
}

bool ChangeStreamBatchedEnrichmentStage::shouldDeferEnrichException(const DBException& ex) {
    if (!_showErrorsAsEvents || !change_stream::isConvertibleChangeStreamError(ex.code())) {
        return false;
    }
    stashErrorState(DeferredExceptionKind::kEnrich);
    return true;
}

void ChangeStreamBatchedEnrichmentStage::aboutToSurfaceDeferredException(
    DeferredExceptionKind kind) {
    auto& stash = errorStateFor(kind);
    if (!stash.active) {
        // A cursor-lifecycle exception deferral carries no error state.
        return;
    }
    if (stash.identity) {
        change_stream::recordActiveEventIdentity(pExpCtx, *stash.identity);
    } else {
        // No describable identity: fail closed rather than blame an emitted event.
        pExpCtx->clearActiveChangeStreamEvent();
    }
    if (stash.source) {
        pExpCtx->setActiveChangeStreamErrorSource(*stash.source);
    }
    stash.reset();
}

void ChangeStreamBatchedEnrichmentStage::doDispose() {
    for (auto& state : _deferredErrorStates) {
        state.reset();
    }
    BatchedEnrichmentStage::doDispose();
}

}  // namespace mongo::exec::agg
