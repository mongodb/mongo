// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/s/change_streams/change_stream_db_absent_state_event_handler.h"

#include "mongo/bson/timestamp.h"
#include "mongo/db/pipeline/change_stream.h"
#include "mongo/db/pipeline/change_stream_read_mode.h"
#include "mongo/db/pipeline/data_to_shards_allocation_query_service.h"
#include "mongo/logv2/log.h"
#include "mongo/s/change_streams/shard_targeter_helper.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/util/assert_util.h"

#include <variant>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

#define STAGE_LOG_PREFIX "ChangeStreamShardTargeterDbAbsentStateEventHandler: "

namespace mongo {

ShardTargeterDecision ChangeStreamShardTargeterDbAbsentStateEventHandler::handleEvent(
    OperationContext* opCtx,
    const ControlEvent& event,
    ChangeStreamShardTargeterStateEventHandlingContext& ctx,
    ChangeStreamReaderContext& readerCtx) {
    if (std::holds_alternative<NamespacePlacementChangedControlEvent>(event)) {
        const auto& placementChangedEvent = std::get<NamespacePlacementChangedControlEvent>(event);
        tassert(12321702,
                "Only cluster-level (empty namespace) NamespacePlacementChanged events are "
                "expected in DbAbsent state",
                placementChangedEvent.nss.isEmpty());

        // A resume gap hides the placement changes inside it, and the watched database's creation
        // event may be among the hidden ones, so the gap-carrier event cannot say where the data
        // is placed: re-derive the placement at the gap's boundary instead. The boundary minus one
        // tick is passed so that the placement is fetched as of just before the boundary and the
        // cursors open at the boundary, keeping the algorithm's invariant of fetching the placement
        // at time T and opening the cursors at T + 1. Opening at the boundary is safe: the gap
        // event's own post-batch resume token is smaller than the PBRT of the high watermark at the
        // boundary cluster time, so the newly opened cursors never replay the gap event itself.
        if (placementChangedEvent.resumeGapTimestamp) {
            return adoptPlacement(opCtx,
                                  *placementChangedEvent.resumeGapTimestamp - 1,
                                  ctx,
                                  readerCtx,
                                  /*allowEmptyPlacement=*/true);
        }

        // For NamespacePlacementChanged events with empty namespace (FCV downgrade),
        // check if placement history is still available. If not, switch to v1.
        auto allocationToShardsStatus =
            change_streams::getDataToShardsAllocationQueryService(opCtx)
                ->getAllocationToShardsStatus(opCtx, placementChangedEvent.clusterTime);
        if (allocationToShardsStatus == AllocationToShardsStatus::kNotAvailable) {
            LOGV2_DEBUG(12321703,
                        3,
                        STAGE_LOG_PREFIX "Placement history not available, switching to v1",
                        "atClusterTime"_attr = placementChangedEvent.clusterTime,
                        "namespace"_attr = readerCtx.getChangeStream().getNamespace());
            return ShardTargeterDecision::kSwitchToV1;
        }
        return ShardTargeterDecision::kContinue;
    }

    tassert(11600502,
            "Only DatabaseCreatedControlEvent or NamespacePlacementChangedControlEvent can be "
            "processed in DbAbsent state.",
            std::holds_alternative<DatabaseCreatedControlEvent>(event));
    Timestamp clusterTime = std::get<DatabaseCreatedControlEvent>(event).clusterTime;

    return adoptPlacementAfterEventAt(opCtx, clusterTime, ctx, readerCtx);
}

ShardTargeterDecision ChangeStreamShardTargeterDbAbsentStateEventHandler::handleEventInDegradedMode(
    OperationContext* opCtx,
    const ControlEvent& event,
    ChangeStreamShardTargeterStateEventHandlingContext& ctx,
    ChangeStreamReaderContext& readerCtx) {
    tasserted(10922908, "Cannot call 'handleEventInDegradedMode()' with DbAbsentStateEventHandler");
}

ShardTargeterDecision
ChangeStreamShardTargeterDbAbsentStateEventHandler::adoptPlacementAfterEventAt(
    OperationContext* opCtx,
    Timestamp atClusterTime,
    ChangeStreamShardTargeterStateEventHandlingContext& ctx,
    ChangeStreamReaderContext& readerCtx) {
    // The event at 'atClusterTime' was consumed, so the cursors open after it.
    return adoptPlacement(opCtx, atClusterTime, ctx, readerCtx, /*allowEmptyPlacement=*/false);
}

ShardTargeterDecision ChangeStreamShardTargeterDbAbsentStateEventHandler::adoptPlacement(
    OperationContext* opCtx,
    Timestamp atClusterTime,
    ChangeStreamShardTargeterStateEventHandlingContext& ctx,
    ChangeStreamReaderContext& readerCtx,
    bool allowEmptyPlacement) {
    auto placement =
        ctx.getHistoricalPlacementFetcher().fetch(opCtx,
                                                  readerCtx.getChangeStream().getNamespace(),
                                                  atClusterTime,
                                                  /*checkIfPointInTimeIsInFuture=*/false,
                                                  /*ignoreRemovedShards=*/false);
    if (placement.getStatus() == HistoricalPlacementStatus::NotAvailable) {
        return ShardTargeterDecision::kSwitchToV1;
    }

    const auto& shards = placement.getShards();

    LOGV2_DEBUG(12013809,
                3,
                STAGE_LOG_PREFIX "Handling event",
                "changeStream"_attr = readerCtx.getChangeStream(),
                "atClusterTime"_attr = atClusterTime,
                "anyRemovedShardDetected"_attr =
                    placement.getAnyRemovedShardDetected().value_or(false),
                "openCursorAt"_attr = placement.getOpenCursorAt(),
                "nextPlacementChangedAt"_attr = placement.getNextPlacementChangedAt(),
                "isCursorOnConfigServerOpen"_attr = readerCtx.isCursorOnConfigServerOpen(),
                "currentActiveShards"_attr = readerCtx.getCurrentlyTargetedDataShards(),
                "shards"_attr = shards);
    // Validate status and other fields of historical placement result.
    change_streams::assertHistoricalPlacementStatusOK(placement);
    change_streams::assertHistoricalPlacementHasNoSegment(placement);

    // Nothing at 'atClusterTime' may be legitimately placed: a resume gap can sit either side of
    // the watched database's creation, so an empty placement means the database still does not
    // exist and the DbAbsent state is kept (the caller opted into that with
    // 'allowEmptyPlacement'). Otherwise the placement is adopted and the state becomes DbPresent.
    tassert(10915201,
            "HistoricalPlacementStatus must have at least one shard unless an empty placement is "
            "allowed",
            !shards.empty() || allowEmptyPlacement);

    if (shards.empty()) {
        return ShardTargeterDecision::kContinue;
    }

    readerCtx.closeCursorOnConfigServer();
    stdx::unordered_set<ShardId> shardSet(std::make_move_iterator(shards.begin()),
                                          std::make_move_iterator(shards.end()));
    readerCtx.openCursorsOnDataShards(atClusterTime + 1, shardSet);

    ctx.setEventHandler(buildDbPresentStateEventHandler());
    return ShardTargeterDecision::kContinue;
}

}  // namespace mongo
