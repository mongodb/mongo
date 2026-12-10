// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/agg/batched_enrichment_stage.h"
#include "mongo/db/pipeline/change_stream_error_source.h"

#include <array>
#include <string_view>

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo::exec::agg {

/**
 * Change-stream specialization of BatchedEnrichmentStage implementing the 'showErrorsAsEvents'
 * error-event protocol, so no change-stream logic leaks into the feature-agnostic batching base
 * (shared with $search idLookup). Records each event's identity before enrichment and again at
 * emission, and defers convertible failures behind the results already produced so the top
 * conversion point emits their error events in stream order. A stream that did not opt in behaves
 * exactly like its base.
 */
class ChangeStreamBatchedEnrichmentStage : public BatchedEnrichmentStage {
protected:
    ChangeStreamBatchedEnrichmentStage(std::string_view stageName,
                                       const boost::intrusive_ptr<ExpressionContext>& pExpCtx,
                                       Limits limits,
                                       BatchedEnrichmentStatsRecorder batchStatsRecorder);

    void aboutToEnrichEvent(const Document& event) override;
    void aboutToEmitEvent(const Document& event) override;
    bool shouldDeferUpstreamException(const DBException& ex, bool hasBufferedInput) override;
    bool shouldDeferEnrichException(const DBException& ex) override;
    void aboutToSurfaceDeferredException(DeferredExceptionKind kind) override;
    void doDispose() override;

private:
    // The identity of the event a deferred failure failed on (absent = no describable identity,
    // fail closed) and the error source the failing lookup set (absent = user-pipeline default).
    struct DeferredErrorState {
        bool active = false;
        boost::optional<Document> identity;
        boost::optional<ChangeStreamErrorSource> source;

        void reset() {
            active = false;
            identity.reset();
            source.reset();
        }
    };

    // Stashes the error state for the deferred failure of 'kind' and clears the source slot, so it
    // cannot label the results emitted ahead of the failure.
    void stashErrorState(DeferredExceptionKind kind);

    DeferredErrorState& errorStateFor(DeferredExceptionKind kind) {
        return _deferredErrorStates[static_cast<size_t>(kind)];
    }

    // One state per deferred-failure kind in the base: both can be pending at once. The upstream
    // one is only engaged for an error-event deferral, not for cursor-lifecycle exceptions.
    std::array<DeferredErrorState, 2> _deferredErrorStates;

    // Cached: the check must stay off the per-event hot path.
    const bool _showErrorsAsEvents;
};

}  // namespace mongo::exec::agg
