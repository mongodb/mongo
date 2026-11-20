// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/change_stream_topology_helpers.h"

#include "mongo/bson/timestamp.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/logical_time.h"
#include "mongo/db/pipeline/aggregate_command_gen.h"
#include "mongo/db/pipeline/aggregation_request_helper.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/document_source_change_stream.h"
#include "mongo/db/pipeline/document_source_change_stream_gen.h"
#include "mongo/db/pipeline/end_of_transaction_rebuild_state.h"
#include "mongo/db/pipeline/optimization/optimize.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/db/pipeline/sharded_agg_helpers.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/serialization_context.h"

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo::change_stream::topology_helpers {

BSONObj replaceResumeTokenAndVersionInCommand(
    Document resumeToken,
    const BSONObj& originalAggregateCommand,
    const boost::optional<ChangeStreamReaderVersionEnum>& changeStreamVersion,
    bool isNewShard) {
    Document originalCmd(originalAggregateCommand);
    auto pipeline = originalCmd[AggregateCommandRequest::kPipelineFieldName].getArray();

    // A $changeStream must be the first element of the pipeline in order to be able
    // to replace (or add) a resume token.
    tassert(5549102,
            "Invalid $changeStream command object",
            !pipeline[0][DocumentSourceChangeStream::kStageName].missing());

    MutableDocument changeStreamStage(
        pipeline[0][DocumentSourceChangeStream::kStageName].getDocument());

    if (changeStreamVersion.has_value()) {
        changeStreamStage[DocumentSourceChangeStreamSpec::kVersionFieldName] =
            Value(idl::serialize(*changeStreamVersion));
    }

    // Provide 'resumeToken' as part 'startAfter' for resuming the changeStream. 'startAfter' and
    // not 'resumeAfter' attribute is provided, to allow opening the change stream cursors  with an
    // invalidation 'resumeToken' resume token.
    // All other forms of resuming the change stream are set to null if provided in the original
    // command.
    changeStreamStage[DocumentSourceChangeStreamSpec::kStartAfterFieldName] = Value(resumeToken);
    changeStreamStage[DocumentSourceChangeStreamSpec::kStartAtOperationTimeFieldName] = Value();
    changeStreamStage[DocumentSourceChangeStreamSpec::kResumeAfterFieldName] = Value();

    // A shard that joins an already-open stream must start scanning at its own resume point, not at
    // the internal backfill floor of an earlier end-of-transaction rebuild that the rebuilt
    // stream's command still carries. Drop the kBackfillingStartAtOperationTimeFieldName field for
    // such a shard; the stream's own cursor set keeps it, because those cursors do scan from the
    // backfill floor.
    if (isNewShard) {
        changeStreamStage
            [DocumentSourceChangeStreamSpec::kBackfillingStartAtOperationTimeFieldName] = Value();
    }

    pipeline[0] =
        Value(Document{{DocumentSourceChangeStream::kStageName, changeStreamStage.freeze()}});
    MutableDocument newCmd(std::move(originalCmd));
    newCmd[AggregateCommandRequest::kPipelineFieldName] = Value(std::move(pipeline));
    return newCmd.freeze().toBson();
}

bool commandCarriesBackfillingStartAtOperationTime(const BSONObj& aggregateCommand) {
    const auto pipeline = aggregateCommand[AggregateCommandRequest::kPipelineFieldName].Array();
    if (pipeline.empty()) {
        return false;
    }
    const auto changeStreamStage = pipeline[0][DocumentSourceChangeStream::kStageName];
    if (changeStreamStage.eoo()) {
        return false;
    }
    return changeStreamStage.Obj().hasField(
        DocumentSourceChangeStreamSpec::kBackfillingStartAtOperationTimeFieldName);
}

BSONObj createUpdatedCommandForNewShard(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    Timestamp atClusterTime,
    const BSONObj& originalAggregateCommand,
    const boost::optional<ChangeStreamReaderVersionEnum>& changeStreamVersion,
    bool isNewShard) {
    return createUpdatedCommandForNewShard(
        expCtx,
        ResumeToken::makeHighWaterMarkToken(atClusterTime, expCtx->getChangeStreamTokenVersion()),
        originalAggregateCommand,
        changeStreamVersion,
        isNewShard);
}

BSONObj createUpdatedCommandForNewShard(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const ResumeToken& resumeTokenForNewShard,
    const BSONObj& originalAggregateCommand,
    const boost::optional<ChangeStreamReaderVersionEnum>& changeStreamVersion,
    bool isNewShard) {
    // Create a new shard command object containing the new resume token, adding the 'resumeAfter'
    // field to the '$changeStream' spec. An example input 'originalAggregateCommand' is:
    // {"aggregate":"test","pipeline":[{"$changeStream":{"fullDocument":"default"}}],"cursor":{"batchSize":101}}
    BSONObj shardCommand =
        replaceResumeTokenAndVersionInCommand(resumeTokenForNewShard.toDocument(),
                                              originalAggregateCommand,
                                              changeStreamVersion,
                                              isNewShard);

    tassert(7663502,
            str::stream() << "SerializationContext on the expCtx should not be empty, with ns: "
                          << expCtx->getNamespaceString().toStringForErrorMsg(),
            expCtx->getSerializationContext() != SerializationContext::stateDefault());

    // The router rebuilds a change stream for an end-of-transaction lookback by re-running its
    // command with the internal-only 'backfillingStartAtOperationTime' field. That field survives
    // on the rebuilt stream's command, and re-parsing the shard command below would reject it as
    // consumer input, because the decoration that authorizes it is set only while the router
    // performs the rebuild itself, not while it later re-parses the rebuilt stream's command to
    // target shards. Re-authorize it here for the duration of the build.
    //
    // Decide from the shard command that is about to be parsed, not from 'expCtx's spec: parsing a
    // previous shard command overwrites that shared spec, so reading it here could see a stripped
    // copy left by an earlier new-shard build and fail to re-authorize the field a later build of
    // the stream's own cursor set still carries.
    boost::optional<bool> previousRebuildInProgress;
    if (commandCarriesBackfillingStartAtOperationTime(shardCommand)) {
        auto* opCtx = expCtx->getOperationContext();
        auto& rebuildState = kEndOfTransactionRebuildState(opCtx);
        previousRebuildInProgress = rebuildState.rebuildInProgress;
        rebuildState.rebuildInProgress = true;
    }
    ON_BLOCK_EXIT([&] {
        if (previousRebuildInProgress) {
            kEndOfTransactionRebuildState(expCtx->getOperationContext()).rebuildInProgress =
                *previousRebuildInProgress;
        }
    });

    // Parse and optimize the pipeline. This will also insert all internal change stream stages into
    // the pipeline.
    pipeline_factory::MakePipelineOptions opts{.alreadyOptimized = false,
                                               .attachCursorSource = false};

    auto pipeline = pipeline_factory::makePipeline(
        shardCommand[AggregateCommandRequest::kPipelineFieldName], expCtx, opts);

    // Split the full pipeline to get the shard pipeline.
    auto splitPipelines = sharded_agg_helpers::SplitPipeline::split(std::move(pipeline));

    // Create the new command that will run on the shard.
    return sharded_agg_helpers::createCommandForTargetedShards(expCtx,
                                                               Document{shardCommand},
                                                               splitPipelines,
                                                               boost::none, /* exchangeSpec */
                                                               /*needsMerge=*/true,
                                                               /*explain=*/boost::none);
}

}  // namespace mongo::change_stream::topology_helpers
