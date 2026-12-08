// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/s/change_streams/change_stream_shard_targeter_state_event_handler.h"
#include "mongo/util/modules.h"

namespace mongo {

class ChangeStreamShardTargeterDbAbsentStateEventHandler
    : public ChangeStreamShardTargeterStateEventHandler {
public:
    ChangeStreamShardTargeterStateEventHandler::DbPresenceState getDbPresenceState()
        const override {
        return ChangeStreamShardTargeterStateEventHandler::DbPresenceState::kDbAbsent;
    }

    /**
     * Handles NamespacePlacementChangedControlEvent and DatabaseCreatedControlEvent by fetching
     * the placement history, closing the cursor on the configsvr and opening a cursor on the data
     * shards. A gap-driven placement change re-derives the placement at the gap's boundary.
     * Tasserts for other control events, as it violates a design invariant.
     */
    ShardTargeterDecision handleEvent(OperationContext* opCtx,
                                      const ControlEvent& event,
                                      ChangeStreamShardTargeterStateEventHandlingContext& ctx,
                                      ChangeStreamReaderContext& readerCtx) override;

    /**
     * Always tasserts. This method should not be called for this state, as it violates the design
     * invariant.
     */
    ShardTargeterDecision handleEventInDegradedMode(
        OperationContext* opCtx,
        const ControlEvent& event,
        ChangeStreamShardTargeterStateEventHandlingContext& ctx,
        ChangeStreamReaderContext& readerCtx) override;

    /**
     * Builds the corresponding ChangeStreamShardTargeterStateEventHandler for handling control
     * events in DbPresent state.
     */
    virtual std::unique_ptr<ChangeStreamShardTargeterStateEventHandler>
    buildDbPresentStateEventHandler() const = 0;

    /**
     * Adopts the placement as of 'atClusterTime' after consuming the control event which carried
     * it: fetches the placement and opens the data shards' cursors after 'atClusterTime'.
     */
    ShardTargeterDecision adoptPlacementAfterEventAt(
        OperationContext* opCtx,
        Timestamp atClusterTime,
        ChangeStreamShardTargeterStateEventHandlingContext& ctx,
        ChangeStreamReaderContext& readerCtx);

private:
    /**
     * Fetches the placement as of 'atClusterTime' and adopts it: closes the config server cursor
     * and opens the data shards' cursors at 'atClusterTime + 1', transitioning to the DbPresent
     * state. Returns kSwitchToV1 when the placement history is not available; stays DbAbsent when
     * nothing is placed at that time and 'allowEmptyPlacement' is set.
     */
    ShardTargeterDecision adoptPlacement(OperationContext* opCtx,
                                         Timestamp atClusterTime,
                                         ChangeStreamShardTargeterStateEventHandlingContext& ctx,
                                         ChangeStreamReaderContext& readerCtx,
                                         bool allowEmptyPlacement);
};

}  // namespace mongo
