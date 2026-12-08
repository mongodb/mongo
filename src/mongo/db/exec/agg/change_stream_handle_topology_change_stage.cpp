// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/change_stream_handle_topology_change_stage.h"

#include "mongo/bson/timestamp.h"
#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/logical_time.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/change_stream_topology_helpers.h"
#include "mongo/db/pipeline/document_source_change_stream_handle_topology_change.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/s/query/exec/establish_cursors.h"
#include "mongo/s/query/exec/shard_tag.h"

#include <string_view>

namespace mongo {

boost::intrusive_ptr<exec::agg::Stage> documentSourceChangeStreamHandleTopologyChangeToStageFn(
    const boost::intrusive_ptr<DocumentSource>& documentSource) {
    auto* changeStreamHandleTopologyChangeDS =
        dynamic_cast<DocumentSourceChangeStreamHandleTopologyChange*>(documentSource.get());

    tassert(10561309,
            "expected 'DocumentSourceChangeStreamHandleTopologyChange' type",
            changeStreamHandleTopologyChangeDS);

    return make_intrusive<exec::agg::ChangeStreamHandleTopologyChangeStage>(
        changeStreamHandleTopologyChangeDS->kStageName,
        changeStreamHandleTopologyChangeDS->getExpCtx());
}

namespace exec::agg {

REGISTER_AGG_STAGE_MAPPING(_internalChangeStreamHandleTopologyChange,
                           DocumentSourceChangeStreamHandleTopologyChange::id,
                           documentSourceChangeStreamHandleTopologyChangeToStageFn)

namespace {
// Returns true if the change stream document is an event in 'config.shards'.
bool isShardConfigEvent(const Document& eventDoc) {
    auto opType = eventDoc[DocumentSourceChangeStream::kOperationTypeField];

    // If opType isn't a string, then this document has been manipulated. This means it cannot have
    // been produced by the internal shard-monitoring cursor that we opened on the config servers.
    if (opType.getType() != BSONType::string) {
        return false;
    }

    using namespace std::literals::string_view_literals;
    // Check whether this event occurred on the config.shards collection.
    auto nsObj = eventDoc[DocumentSourceChangeStream::kNamespaceField];
    auto nsDB = nsObj["db"sv];
    auto nsColl = nsObj["coll"sv];
    const bool isConfigDotShardsEvent = nsDB.getType() == BSONType::string &&
        nsDB.getStringData() == NamespaceString::kConfigsvrShardsNamespace.db(omitTenant) &&
        nsColl.getType() == BSONType::string &&
        nsColl.getStringData() == NamespaceString::kConfigsvrShardsNamespace.coll();

    // If it isn't from config.shards, treat it as a normal user event.
    if (!isConfigDotShardsEvent) {
        return false;
    }

    // We need to validate that this event hasn't been faked by a user projection in a way that
    // would cause us to tassert. Check the clusterTime field, which is needed to determine the
    // point from which the new shard should start reporting change events.
    if (eventDoc[DocumentSourceChangeStream::kClusterTimeField].getType() != BSONType::timestamp) {
        return false;
    }
    // Check the fullDocument field, which should contain details of the new shard's name and hosts.
    auto fullDocument = eventDoc[DocumentSourceChangeStream::kFullDocumentField];
    if (opType.getStringData() == "insert"sv && fullDocument.getType() != BSONType::object) {
        return false;
    }

    // The event is on config.shards and is well-formed. It is still possible that it is a forgery,
    // but all the user can do is cause their own stream to uassert.
    return true;
}
}  // namespace

ChangeStreamHandleTopologyChangeStage::ChangeStreamHandleTopologyChangeStage(
    std::string_view stageName, const boost::intrusive_ptr<ExpressionContext>& pExpCtx)
    : Stage(stageName, pExpCtx) {}

GetNextResult ChangeStreamHandleTopologyChangeStage::doGetNext() {
    // For the first call to the 'doGetNext', the '_mergeCursors' will be null and must be
    // populated. We also resolve the original aggregation command from the expression context.
    if (!_mergeCursors) {
        _mergeCursors = dynamic_cast<MergeCursorsStage*>(pSource);
        _originalAggregateCommand = pExpCtx->getOriginalAggregateCommand().getOwned();

        tassert(5549100, "Missing $mergeCursors stage", _mergeCursors);
        tassert(
            5549101, "Empty $changeStream command object", !_originalAggregateCommand.isEmpty());

        const auto& spec = getContext()->getChangeStreamSpec();
        tassert(12454000, "Missing change stream spec on ExpressionContext", spec);
        _originalResumeTokenClusterTime =
            change_stream::resolveResumeTokenFromSpec(getContext(), *spec).clusterTime;
    }

    auto childResult = pSource->getNext();

    // If this is an insertion into the 'config.shards' collection, open a cursor on the new shard.
    while (childResult.isAdvanced() && isShardConfigEvent(childResult.getDocument())) {
        auto opType = childResult.getDocument()[DocumentSourceChangeStream::kOperationTypeField];
        if (opType.getStringData() == DocumentSourceChangeStream::kInsertOpType) {
            addNewShardCursors(childResult.getDocument());
        }
        // For shard removal or update, we do nothing.
        childResult = pSource->getNext();
    }

    // A resume-gap error event reports a rolled-over oplog range. Shard additions are normally
    // detected by the monitoring cursor over 'config.shards' on the config server, which is
    // unaffected by that rollover; but if the monitor missed an addition (e.g. its own history
    // was lost), react to the gap by refreshing the set of shards, so the stream reads the shards
    // registered now. Opted-in streams only, as only they receive resume-gap events.
    if (childResult.isAdvanced() && isResumeGapEvent(childResult.getDocument()) &&
        change_stream::changeStreamShowsErrorsAsEvents(getContext())) {
        refreshShardCursors(
            childResult.getDocument().metadata().getChangeStreamResumeGapTimestamp());
    }
    return childResult;
}

void ChangeStreamHandleTopologyChangeStage::refreshShardCursors(Timestamp earliestOplogTimestamp) {
    // A resume gap may hide the discovery of shards added while the stream was open. Reload the
    // shard registry and open cursors on any registered shard which does not have one yet.
    //
    // The new cursors must open exactly at 'earliestOplogTimestamp': everything before it is
    // reported as lost by the gap event, and nothing at it has been read yet, so opening later
    // would silently skip the event at 'earliestOplogTimestamp', and opening earlier would emit
    // events older than the gap event's PBRT and break the stream's monotonicity invariant.
    auto* opCtx = pExpCtx->getOperationContext();
    Grid::get(opCtx)->shardRegistry()->reload(opCtx);

    for (const auto& shardId : Grid::get(opCtx)->shardRegistry()->getAllShardIds(opCtx)) {
        if (_mergeCursors->hasShardId(shardId.toString())) {
            continue;
        }
        auto shard = uassertStatusOK(Grid::get(opCtx)->shardRegistry()->getShard(opCtx, shardId));
        const auto newShardDetectedObj =
            Document{{DocumentSourceChangeStream::kFullDocumentField,
                      Document{
                          {"_id", shardId.toString()},
                          {"host", shard->getConnString().toString()},
                      }},
                     {DocumentSourceChangeStream::kClusterTimeField, earliestOplogTimestamp}};
        const Timestamp cursorStartTime =
            std::max(earliestOplogTimestamp, _originalResumeTokenClusterTime);
        _mergeCursors->addNewShardCursors(
            establishShardCursorsOnNewShards(newShardDetectedObj, cursorStartTime),
            ShardTag::kDefault);
    }
}

bool ChangeStreamHandleTopologyChangeStage::isResumeGapEvent(const Document& eventDoc) {
    // Trust only the metadata, never the body: user reshaping stages can rewrite the body but
    // cannot forge or strip metadata. Only the server-internal stage synthesizing a resume gap
    // sets this timestamp, so its presence identifies a genuine gap.
    return eventDoc.metadata().hasChangeStreamResumeGapTimestamp();
}

void ChangeStreamHandleTopologyChangeStage::addNewShardCursors(
    const Document& newShardDetectedObj) {
    // This stage is only used by v1 change stream readers, which does not close any existing remote
    // cursors. Because cursors are never closed, we can always go with the default shard tag for
    // all cursors.
    // The detection event at 'shardAddedTime' was already consumed, so the new cursor starts one
    // past it. Starting at max() with the original resume token keeps the PBRT from regressing:
    // without it, opening a stream at a future startAtOperationTime and then adding a shard would
    // open the new cursor at the shard-added time, causing the PBRT to regress and pre-future
    // events to leak through.
    const Timestamp shardAddedTime =
        newShardDetectedObj[DocumentSourceChangeStream::kClusterTimeField].getTimestamp();
    const LogicalTime shardAddedLogicalTime{shardAddedTime};
    const Timestamp cursorStartTime =
        std::max(shardAddedLogicalTime.addTicks(1).asTimestamp(), _originalResumeTokenClusterTime);
    _mergeCursors->addNewShardCursors(
        establishShardCursorsOnNewShards(newShardDetectedObj, cursorStartTime), ShardTag::kDefault);
}

std::vector<RemoteCursor> ChangeStreamHandleTopologyChangeStage::establishShardCursorsOnNewShards(
    const Document& newShardDetectedObj, Timestamp cursorStartTime) {
    // Reload the shard registry to see the new shard.
    auto* opCtx = pExpCtx->getOperationContext();
    Grid::get(opCtx)->shardRegistry()->reload(opCtx);

    // Parse the new shard's information from the document inserted into 'config.shards'.
    auto newShardSpec = newShardDetectedObj[DocumentSourceChangeStream::kFullDocumentField];
    auto newShard = uassertStatusOK(ShardType::fromBSON(newShardSpec.getDocument().toBson()));

    // Make sure we are not attempting to open a cursor on a shard that already has one.
    if (_mergeCursors->hasShardId(newShard.getName())) {
        return {};
    }

    // The caller decides the cursor start time: the shard-added path starts one past the
    // detection time, whose event was already consumed, and the resume gap path starts at the
    // gap boundary itself, whose event survived the rollover and must be delivered.
    auto cmdObj = change_stream::topology_helpers::createUpdatedCommandForNewShard(
        pExpCtx,
        cursorStartTime,
        _originalAggregateCommand,
        ChangeStreamReaderVersionEnum::kV1,
        /*isNewShard=*/true);

    const bool allowPartialResults = false;  // partial results are not allowed
    return establishCursors(
        opCtx,
        pExpCtx->getMongoProcessInterface()->getTaskExecutor(/* withNullCheck */ false),
        pExpCtx->getNamespaceString(),
        ReadPreferenceSetting::get(opCtx),
        {{newShard.getName(), cmdObj}},
        allowPartialResults);
}

}  // namespace exec::agg
}  // namespace mongo
