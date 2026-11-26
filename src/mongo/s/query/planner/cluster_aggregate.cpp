// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/s/query/planner/cluster_aggregate.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/crypto/fle_field_schema_gen.h"
#include "mongo/db/basic_types.h"
#include "mongo/db/basic_types_gen.h"
#include "mongo/db/curop.h"
#include "mongo/db/curop_failpoint_helpers.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/extension/host/extension_vector_search_server_status.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/fle_crud.h"
#include "mongo/db/global_catalog/chunk_manager.h"
#include "mongo/db/global_catalog/ddl/cluster_ddl.h"
#include "mongo/db/global_catalog/type_collection_common_types_gen.h"
#include "mongo/db/incremental_feature_rollout.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/aggregate_command_gen.h"
#include "mongo/db/pipeline/aggregation_hint_translation.h"
#include "mongo/db/pipeline/aggregation_request_helper.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/document_source_change_stream.h"
#include "mongo/db/pipeline/document_source_change_stream_gen.h"
#include "mongo/db/pipeline/document_source_geo_near.h"
#include "mongo/db/pipeline/document_source_internal_unpack_bucket.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/pipeline/expression_context_diagnostic_printer.h"
#include "mongo/db/pipeline/lite_parsed_desugarer.h"
#include "mongo/db/pipeline/lite_parsed_pipeline.h"
#include "mongo/db/pipeline/optimization/optimize.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/db/pipeline/process_interface/mongos_process_interface.h"
#include "mongo/db/pipeline/resolved_namespace.h"
#include "mongo/db/pipeline/search/document_source_search.h"
#include "mongo/db/pipeline/search/search_helper.h"
#include "mongo/db/pipeline/search/search_helper_bson_obj.h"
#include "mongo/db/pipeline/sharded_agg_helpers.h"
#include "mongo/db/pipeline/visitors/document_source_visitor_docs_needed_bounds.h"
#include "mongo/db/query/collation/collator_factory_interface.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/explain_common.h"
#include "mongo/db/query/explain_options.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_knob_descriptors_execution.h"
#include "mongo/db/query/query_settings/query_settings_service.h"
#include "mongo/db/query/query_shape/agg_cmd_shape.h"
#include "mongo/db/query/query_stats/agg_key.h"
#include "mongo/db/query/query_stats/key.h"
#include "mongo/db/query/query_stats/query_stats.h"
#include "mongo/db/query/shard_key_diagnostic_printer.h"
#include "mongo/db/query/tailable_mode_gen.h"
#include "mongo/db/query/util/retry.h"
#include "mongo/db/router_role/cluster_commands_helpers.h"
#include "mongo/db/router_role/routing_cache/catalog_cache.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/db/shard_role/shard_catalog/collection_uuid_mismatch_info.h"
#include "mongo/db/shard_role/shard_catalog/raw_data_operation.h"
#include "mongo/db/sharding_environment/client/num_hosts_targeted_metrics.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/timeseries/timeseries_gen.h"
#include "mongo/db/timeseries/timeseries_options.h"
#include "mongo/db/version_context.h"
#include "mongo/db/versioning_protocol/database_version.h"
#include "mongo/db/views/pipeline_resolver.h"
#include "mongo/executor/task_executor_pool.h"
#include "mongo/s/query/exec/cluster_cursor_manager.h"
#include "mongo/s/query/exec/collect_query_stats_mongos.h"
#include "mongo/s/query/planner/cluster_aggregation_planner.h"
#include "mongo/s/transaction_router.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/intrusive_counter.h"
#include "mongo/util/net/socket_utils.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"
#include "mongo/util/string_map.h"
#include "mongo/util/uuid.h"

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/node_hash_set.h>
#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kCommand

namespace mongo {
using namespace std::literals::string_view_literals;

constexpr unsigned ClusterAggregate::kMaxViewRetries;
using sharded_agg_helpers::PipelineDataSource;

namespace {

MONGO_FAIL_POINT_DEFINE(hangBeforeRetryingAggregateAfterViewKickback);
MONGO_FAIL_POINT_DEFINE(failEndOfTransactionBackfillRebuildEmptyResult);

// Ticks for server-side Javascript deprecation log messages.
Rarely _samplerAccumulatorJs, _samplerFunctionJs;

// "Resolve" involved namespaces into a map. We won't try to execute anything on a mongos, but we
// still have to populate this map so that any $lookups, etc. will be able to have a resolved view
// definition. It's okay that this is incorrect, we will repopulate the real namespace map on the
// mongod. Note that this function must be called before forwarding an aggregation command on an
// unsharded collection, in order to verify that the involved namespaces are allowed to be sharded.
auto resolveInvolvedNamespaces(const stdx::unordered_set<NamespaceString>& involvedNamespaces) {
    ResolvedNamespaceMap resolvedNamespaces;
    for (auto&& nss : involvedNamespaces) {
        resolvedNamespaces.try_emplace(nss, nss, std::vector<BSONObj>{});
    }
    return resolvedNamespaces;
}

Document serializeForPassthrough(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                 const AggregateCommandRequest& request,
                                 const NamespaceString& executionNs) {
    auto req = request;
    // 'allowPartialResults' is a router-only option and must never be forwarded to a shard. Strip
    // it from the passthrough serialization, which is used both for the command echoed back in
    // explain output and for the command dispatched to a designated merging shard.
    req.setAllowPartialResults(OptionalBool());

    // Reset all generic arguments besides those needed for the aggregation itself.
    // Other generic arguments that need to be set like txnNumber, lsid, ifrFlags, etc. will be
    // attached later.
    // TODO: SERVER-90827 Only reset arguments not suitable for passing through to shards.
    auto maxTimeMS = req.getMaxTimeMS();
    auto readConcern = req.getReadConcern();
    auto writeConcern = req.getWriteConcern();
    auto rawData = req.getRawData();
    req.setGenericArguments({});
    req.setMaxTimeMS(maxTimeMS);
    req.setReadConcern(std::move(readConcern));
    req.setWriteConcern(std::move(writeConcern));
    req.setRawData(rawData);

    aggregation_request_helper::addQuerySettingsToRequest(req, expCtx);

    // Pass the queryShapeHash to the shards. We must validate that all participating shards can
    // understand 'originalQueryShapeHash' and therefore check the feature flag. We use the last
    // LTS when the FCV is uninitialized, even though aggregates cannot execute during initial sync.
    // This is because the feature is exclusively for observability enhancements and should only be
    // applied when we are confident that the shard can correctly read this field, ensuring the
    // query will not error.
    if (!req.getExplain().has_value() &&
        feature_flags::gFeatureFlagOriginalQueryShapeHash.isEnabledUseLastLTSFCVWhenUninitialized(
            VersionContext::getDecoration(expCtx->getOperationContext()),
            serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
        if (auto&& queryShapeHash =
                CurOp::get(expCtx->getOperationContext())->debug().getQueryShapeHash()) {
            req.setOriginalQueryShapeHash(queryShapeHash);
        }
    }

    auto cmdObj =
        isRawDataOperation(expCtx->getOperationContext()) && req.getNamespace() != executionNs
        ? rewriteCommandForRawDataOperation<AggregateCommandRequest>(req.toBSON(),
                                                                     executionNs.coll())
        : req.toBSON();

    return Document(cmdObj);
}

/**
 * A '$_passthroughToShard' change stream is forwarded unparsed to the shard, which runs it as the
 * router's internal user and so cannot tell whether the actual user may read system.js. If the
 * stream uses 'showSystemEvents' and the user is not authorized for system.js events, add a $match
 * right after $changeStream that drops them, before any user stage can change the event shape.
 */
Document filterSystemJsEventsForPassthroughIfNeeded(OperationContext* opCtx,
                                                    const NamespaceString& nss,
                                                    Document cmd) {
    auto pipeline = cmd[AggregateCommandRequest::kPipelineFieldName].getArray();
    if (pipeline.empty()) {
        return cmd;
    }
    const auto spec = pipeline[0][DocumentSourceChangeStream::kStageName];
    if (spec.getType() != BSONType::object ||
        !spec[DocumentSourceChangeStreamSpec::kShowSystemEventsFieldName].coerceToBool() ||
        DocumentSourceChangeStream::isAuthorizedForSystemJsEvents(opCtx, nss)) {
        return cmd;
    }

    constexpr auto systemJs = NamespaceString::kSystemDotJavascriptCollectionName;
    pipeline.insert(pipeline.begin() + 1,
                    Value(BSON("$match" << BSON("ns.coll" << BSON("$ne" << systemJs) << "to.coll"
                                                          << BSON("$ne" << systemJs)))));
    MutableDocument newCmd(std::move(cmd));
    newCmd[AggregateCommandRequest::kPipelineFieldName] = Value(std::move(pipeline));
    return newCmd.freeze();
}

// Build an appropriate ExpressionContext for the pipeline. This helper instantiates an appropriate
// collator, creates a MongoProcessInterface for use by the pipeline's stages, and sets the
// collection UUID if provided.
boost::intrusive_ptr<ExpressionContext> makeExpressionContext(
    OperationContext* opCtx,
    const AggregateCommandRequest& request,
    const boost::optional<CollectionRoutingInfo>& cri,
    const NamespaceString& executionNs,
    const NamespaceString& requestNs,
    BSONObj collationObj,
    boost::optional<UUID> uuid,
    ResolvedNamespaceMap resolvedNamespaces,
    bool hasChangeStream,
    boost::optional<ExplainOptions::Verbosity> verbosity,
    ExpressionContextCollationMatchesDefault collationMatchesDefault,
    std::shared_ptr<IncrementalFeatureRolloutContext> ifrContext = nullptr) {

    std::unique_ptr<CollatorInterface> collation;
    if (!collationObj.isEmpty()) {
        // This will be null if attempting to build an interface for the simple collator.
        collation = uassertStatusOK(
            CollatorFactoryInterface::get(opCtx->getServiceContext())->makeFromBSON(collationObj));
    }

    // Create the expression context, and set 'inRouter' to true. We explicitly do *not* set
    // mergeCtx->tempDir.
    auto mergeCtx = ExpressionContextBuilder{}
                        .fromRequest(opCtx, request)
                        .explain(verbosity)
                        .ifrContext(std::move(ifrContext))
                        .collator(std::move(collation))
                        .mongoProcessInterface(std::make_shared<MongosProcessInterface>(
                            Grid::get(opCtx)->getExecutorPool()->getArbitraryExecutor()))
                        .resolvedNamespace(std::move(resolvedNamespaces))
                        .originalNs(requestNs)
                        .mayDbProfile(true)
                        .inRouter(true)
                        .collUUID(uuid)
                        .collationMatchesDefault(collationMatchesDefault)
                        .build();

    if (!(cri && cri->hasRoutingTable()) && collationObj.isEmpty()) {
        mergeCtx->setIgnoreCollator();
    }

    // Serialize the 'AggregateCommandRequest' and save it so that the original command can be
    // reconstructed for dispatch to a new shard, which is sometimes necessary for change streams
    // pipelines.
    if (hasChangeStream) {
        mergeCtx->setOriginalAggregateCommand(
            serializeForPassthrough(mergeCtx, request, executionNs).toBson());
    }

    return mergeCtx;
}

void appendEmptyResultSetWithStatus(OperationContext* opCtx,
                                    const NamespaceString& nss,
                                    Status status,
                                    BSONObjBuilder* result) {
    // Rewrite ShardNotFound as NamespaceNotFound so that appendEmptyResultSet swallows it.
    if (status == ErrorCodes::ShardNotFound) {
        status = {ErrorCodes::NamespaceNotFound, status.reason()};
    }
    collectQueryStatsMongos(opCtx, std::move(CurOp::get(opCtx)->debug().getQueryStatsInfo().key));
    appendEmptyResultSet(opCtx, *result, status, nss);
}

void updateHostsTargetedMetrics(OperationContext* opCtx,
                                const NamespaceString& executionNss,
                                const boost::optional<CollectionRoutingInfo>& cri,
                                const stdx::unordered_set<NamespaceString>& involvedNamespaces) {
    if (!cri)
        return;

    // Create a set of ShardIds that own a chunk belonging to any of the collections involved in
    // this pipeline. This will be used to determine whether the pipeline targeted all of the shards
    // that own chunks for any collection involved or not.
    //
    // Note that this will only take into account collections that are sharded. If the namespace is
    // an unsharded collection we will not track which shard owns it here. This is to preserve
    // semantics of the tracked host metrics since unsharded collections are tracked separately on
    // its own value.
    std::set<ShardId> shardsOwningChunks = [&]() {
        std::set<ShardId> shardsIds;

        if (cri->isSharded()) {
            std::set<ShardId> shardIdsForNs;
            // Note: It is fine to use 'getAllShardIds_UNSAFE_NotPointInTime' here because the
            // result is only used to update stats.
            cri->getChunkManager().getAllShardIds_UNSAFE_NotPointInTime(&shardIdsForNs);
            for (const auto& shardId : shardIdsForNs) {
                shardsIds.insert(shardId);
            }
        }

        for (const auto& nss : involvedNamespaces) {
            if (nss == executionNss || nss.isCollectionlessAggregateNS())
                continue;

            // We acquire CRIs for each involved nss through the RoutingContext here, and will rely
            // on whatever info is in the cached routing tables regardless of staleness. It is okay
            // that we haven't validated the tables authoritatively against the shards because this
            // function is only involved in metric tracking, but not query correctness, so it is
            // permissible to see stale info.
            auto resolvedNsCtx = uassertStatusOK(getRoutingContextForTxnCmd(opCtx, {nss}));
            const auto& resolvedNsCri = resolvedNsCtx->getCollectionRoutingInfo(nss);
            if (resolvedNsCri.isSharded()) {
                std::set<ShardId> shardIdsForNs;
                // Note: It is fine to use 'getAllShardIds_UNSAFE_NotPointInTime' here because the
                // result is only used to update stats.
                resolvedNsCri.getChunkManager().getAllShardIds_UNSAFE_NotPointInTime(
                    &shardIdsForNs);
                for (const auto& shardId : shardIdsForNs) {
                    shardsIds.insert(shardId);
                }
            }
        }

        return shardsIds;
    }();

    auto nShardsTargeted = CurOp::get(opCtx)->debug().nShards;
    if (nShardsTargeted > 0) {
        // shardsOwningChunks will only contain something if we targeted a sharded collection in the
        // pipeline.
        bool hasTargetedShardedCollection = !shardsOwningChunks.empty();
        auto targetType = NumHostsTargetedMetrics::get(opCtx).parseTargetType(
            opCtx, nShardsTargeted, shardsOwningChunks.size(), hasTargetedShardedCollection);
        NumHostsTargetedMetrics::get(opCtx).addNumHostsTargeted(
            NumHostsTargetedMetrics::QueryType::kAggregateCmd, targetType);
    }
}

/**
 * Performs validations related to API versioning, time-series stages, and general command
 * validation.
 * Throws UserAssertion if any of the validations fails
 *     - validation of API versioning on each stage on the pipeline
 *     - validation of API versioning on 'AggregateCommandRequest' request
 *     - validation of time-series related stages
 *     - validation of command parameters
 */
void performValidationChecks(const OperationContext* opCtx,
                             const AggregateCommandRequest& request,
                             const LiteParsedPipeline& liteParsedPipeline) {
    liteParsedPipeline.validate(opCtx);
    liteParsedPipeline.validateAllowPartialResults(request);
    aggregation_request_helper::validateRequestWithClient(opCtx, request);
    aggregation_request_helper::validateRequestFromClusterQueryWithoutShardKey(request);

    uassert(51028, "Cannot specify exchange option to a router", !request.getExchange());
    uassert(51143,
            "Cannot specify runtime constants option to a router",
            !request.getLegacyRuntimeConstants());
    uassert(51089,
            str::stream() << "Internal parameter(s) ["
                          << AggregateCommandRequest::kNeedsMergeFieldName << ", "
                          << AggregateCommandRequest::kFromRouterFieldName
                          << "] cannot be set to 'true' when sent to router",
            !request.getNeedsMerge() && !aggregation_request_helper::getFromRouter(request));
    uassert(ErrorCodes::BadValue,
            "Aggregate queries on router may not request or provide a resume token",
            !request.getRequestResumeToken() && !request.getResumeAfter() && !request.getStartAt());
}

/**
 * Appends the give 'bucketMaxSpanSeconds' attribute to the given object buidler for a timeseries
 * unpack stage. 'tsFields' will contain values from the catalog if they were found. Otherwise, we
 * will use the value produced by the kickback exception.
 */
void appendBucketMaxSpan(BSONObjBuilder& bob,
                         const TypeCollectionTimeseriesFields* tsFields,
                         BSONElement oldMaxSpanSeconds) {
    if (tsFields) {
        int32_t bucketSpan = 0;
        auto maxSpanSeconds = tsFields->getBucketMaxSpanSeconds();
        auto granularity = tsFields->getGranularity();
        if (maxSpanSeconds) {
            bucketSpan = *maxSpanSeconds;
        } else {
            bucketSpan = timeseries::getMaxSpanSecondsFromGranularity(
                granularity.get_value_or(BucketGranularityEnum::Seconds));
        }
        bob.append(DocumentSourceInternalUnpackBucket::kBucketMaxSpanSeconds, bucketSpan);
    } else {
        bob.append(oldMaxSpanSeconds);
    }
}

/**
 * Rebuilds the pipeline and possibly updating the granularity value for the 'bucketMaxSpanSeconds'
 * field in the $_internalUnpackBucket stage, since it may be out of date if a 'collMod' operation
 * changed it after the DB primary threw the kickback exception. Also removes the
 * 'usesExtendedRange' field altogether, since an accurate value for this can only be known on the
 * mongod for the respective shard.
 */
std::vector<BSONObj> patchPipelineForTimeSeriesQuery(
    const std::vector<BSONObj>& pipeline, const TypeCollectionTimeseriesFields* tsFields) {
    std::vector<BSONObj> newPipeline;
    for (auto& stage : pipeline) {
        if (stage.firstElementFieldNameStringData() ==
                DocumentSourceInternalUnpackBucket::kStageNameInternal ||
            stage.firstElementFieldNameStringData() ==
                DocumentSourceInternalUnpackBucket::kStageNameExternal) {
            BSONObjBuilder newOptions;
            for (auto& elem : stage.firstElement().Obj()) {
                if (elem.fieldNameStringData() ==
                    DocumentSourceInternalUnpackBucket::kBucketMaxSpanSeconds) {
                    appendBucketMaxSpan(newOptions, tsFields, elem);
                } else if (elem.fieldNameStringData() ==
                           DocumentSourceInternalUnpackBucket::kUsesExtendedRange) {
                    // Omit so that target shard can amend with correct value.
                } else {
                    newOptions.append(elem);
                }
            }
            newPipeline.push_back(
                BSON(stage.firstElementFieldNameStringData() << newOptions.obj()));
            continue;
        }
        newPipeline.push_back(stage);
    }
    return newPipeline;
}

/**
 * The result of parsePipelineAndRegisterQueryStats() below.
 */
struct ParsedAggregationPipeline {
    std::unique_ptr<Pipeline> pipeline;
    bool untrackedIsViewlessTimeseries = false;
};

/**
 * Builds an expCtx with which to parse the request's pipeline, then parses the pipeline and
 * registers the pre-optimized pipeline with query stats collection.
 */
ParsedAggregationPipeline parsePipelineAndRegisterQueryStats(
    OperationContext* opCtx,
    const ClusterAggregate::Namespaces& nsStruct,
    AggregateCommandRequest& request,
    const LiteParsedPipeline& liteParsedPipeline,
    boost::optional<CollectionRoutingInfo> cri,
    bool hasChangeStream,
    bool shouldDoFLERewrite,
    bool requiresCollationForParsingUnshardedAggregate,
    boost::optional<ResolvedNamespace> resolvedView,
    boost::optional<AggregateCommandRequest> originalRequest,
    boost::optional<ExplainOptions::Verbosity> verbosity,
    bool alreadyDesugared,
    std::shared_ptr<IncrementalFeatureRolloutContext> ifrContext = nullptr,
    ResolvedNamespaceMap preResolvedNamespaces = {}) {
    // Populate the collation. If this is a change stream, take the user-defined collation if one
    // exists, or an empty BSONObj otherwise. Change streams never inherit the collection's default
    // collation, and since collectionless aggregations generally run on the 'admin'
    // database, the standard logic would attempt to resolve its non-existent UUID and
    // collation by sending a specious 'listCollections' command to the config servers.
    const cluster_aggregation_planner::ResolvedCollectionInfo collectionInfo = hasChangeStream
        ? cluster_aggregation_planner::
              ResolvedCollectionInfo{request.getCollation().value_or(BSONObj()),
                                     ExpressionContextCollationMatchesDefault::kYes}
        : cluster_aggregation_planner::resolveCollectionInfo(
              opCtx,
              cri,
              nsStruct.executionNss,
              request.getCollation().value_or(BSONObj()),
              requiresCollationForParsingUnshardedAggregate);
    const BSONObj& collationObj = collectionInfo.collation;
    const auto collationMatchesDefault = collectionInfo.collationMatchesDefault;

    bool extensionsInHybridSearchEnabled = ifrContext &&
        ifrContext->getSavedFlagValue(feature_flags::gFeatureFlagExtensionsInsideHybridSearch);
    if (extensionsInHybridSearchEnabled && request.getCollation() &&
        !request.getCollation()->isEmpty()) {
        auto* collatorFactory = CollatorFactoryInterface::get(opCtx->getServiceContext());
        auto requestCollator =
            uassertStatusOK(collatorFactory->makeFromBSON(*request.getCollation()));
        for (const auto& [nss, rn] : preResolvedNamespaces) {
            if (!rn.isInvolvedNamespaceAView()) {
                continue;
            }
            const BSONObj& viewCollation = rn.getDefaultCollation();
            if (viewCollation.isEmpty()) {
                continue;
            }
            auto viewCollator = uassertStatusOK(collatorFactory->makeFromBSON(viewCollation));
            uassert(ErrorCodes::OptionNotSupportedOnView,
                    str::stream() << "Cannot override a view's default collation for view "
                                  << nss.toStringForErrorMsg(),
                    CollatorInterface::collatorsMatch(viewCollator.get(), requestCollator.get()));
        }
    }

    ResolvedNamespaceMap resolvedNamespacesForExpCtx =
        resolveInvolvedNamespaces(liteParsedPipeline.getInvolvedNamespaces());
    for (auto& [nss, rn] : preResolvedNamespaces) {
        resolvedNamespacesForExpCtx.insert_or_assign(nss, std::move(rn));
    }

    // Build an ExpressionContext for the pipeline. This instantiates an appropriate collator,
    // includes all involved namespaces, and creates a shared MongoProcessInterface for use by
    // the pipeline's stages.
    boost::intrusive_ptr<ExpressionContext> expCtx =
        makeExpressionContext(opCtx,
                              request,
                              cri,
                              nsStruct.executionNss,
                              nsStruct.requestedNss,
                              collationObj,
                              /*uuid=*/boost::none,
                              std::move(resolvedNamespacesForExpCtx),
                              hasChangeStream,
                              verbosity,
                              collationMatchesDefault,
                              std::move(ifrContext));

    // If the routing table exists, then the collection is tracked in the router role and we can
    // validate if it is timeseries. If the collection is untracked, this validation will happen in
    // the shard role.
    // TODO SERVER-121094 This can be removed once hybrid search desugars into the internal hybrid
    // search stage.
    if (request.getIsHybridSearch() && cri && cri->hasRoutingTable()) {
        uassert(10557300,
                "$rankFusion and $scoreFusion are unsupported on timeseries collections",
                !(cri->getChunkManager().isTimeseriesCollection()));
    }

    if (resolvedView && originalRequest) {
        const auto& viewName = nsStruct.requestedNss;
        // If applicable, ensure that the resolved namespace is added to the resolvedNamespaces map
        // on the expCtx before calling parseFromLiteParsed(). This is necessary for search on views
        // as parseFromLiteParsed() will first check if a view exists directly on the stage
        // specification and if none is found, will then check for the view using the expCtx. As
        // such, it's necessary to add the resolved namespace to the expCtx prior to any call to
        // parseFromLiteParsed(). Use the original user pipeline (before view resolution) to check
        // for search stages.
        search_helpers::checkAndSetViewOnExpCtx(
            expCtx,
            LiteParsedPipeline(
                *originalRequest,
                false,
                LiteParserOptions{.ifrContext = expCtx->getIfrContext(), .opCtx = opCtx}),
            *resolvedView,
            viewName);
    }

    // Clone and desugar the pipeline if it wasn't already desugared earlier during view handling.
    // If the pipeline is modified by desugaring, a reparse will be required. Otherwise, we can
    // optimize out the reparse.
    auto clonedLPP = liteParsedPipeline.clone();
    const auto wasDesugaredHere =
        !alreadyDesugared && LiteParsedDesugarer::desugar(&clonedLPP, expCtx->getIfrContext());

    auto ifrCtx = expCtx->getIfrContext();
    auto hybridSearchFlagEnabled = ifrCtx &&
        ifrCtx->getSavedFlagValue(feature_flags::gFeatureFlagExtensionsInsideHybridSearch);
    bool criIsSharded = cri && cri->hasRoutingTable();
    if (hybridSearchFlagEnabled && criIsSharded) {
        clonedLPP.validateWithCollectionMetadata(cri.get());
    }

    // Parse the user's original pipeline pre-desugar to capture query stats. Passing through
    // wasDesugaredHere will determine whether a StubMongoProcessInterface will be attached to this
    // parse or not.
    auto pipeline =
        Pipeline::parseFromLiteParsed(liteParsedPipeline, expCtx, nullptr, false, wasDesugaredHere);

    // Compute QueryShapeHash pre-desugar and record it in CurOp.
    query_shape::DeferredQueryShape deferredShape{[&]() {
        return shape_helpers::tryMakeShape<query_shape::AggCmdShape>(
            request,
            nsStruct.executionNss,
            liteParsedPipeline.getInvolvedNamespaces(),
            *pipeline,
            expCtx);
    }};
    auto queryShapeHash = CurOp::get(opCtx)->debug().ensureQueryShapeHash(
        opCtx, [&]() { return shape_helpers::computeQueryShapeHash(expCtx, deferredShape); });

    // Resolve the query settings for this operation.
    {
        auto& service = query_settings::QuerySettingsService::get(opCtx);
        service.initializeSettingsForQuery(expCtx, queryShapeHash, request.getQuerySettings());
    }

    // Skip query stats for queryable encryption and for a getMore's end-of-transaction rebuild
    // aggregate, whose stats the enclosing getMore already records once.
    if (!shouldDoFLERewrite &&
        !change_stream::kEndOfTransactionRebuildState(opCtx).rebuildInGetMore) {
        query_stats::registerRequest(opCtx, nsStruct.executionNss, [&]() {
            uassertStatusOKWithContext(deferredShape->getStatus(), "Failed to compute query shape");
            return std::make_unique<query_stats::AggKey>(
                expCtx,
                request,
                std::move(deferredShape->getValue()),
                std::move(liteParsedPipeline.getInvolvedNamespaces()));
        });
    }

    if (wasDesugaredHere) {
        pipeline = Pipeline::parseFromLiteParsed(clonedLPP, expCtx);
    }

    // TODO SERVER-121094 Delete this duplicated check.
    if (cri && cri->hasRoutingTable()) {
        pipeline->validateWithCollectionMetadata(cri.get());
    }

    if (request.getTranslatedForViewlessTimeseries()) {
        pipeline->setTranslated();
    }

    return {std::move(pipeline), collectionInfo.untrackedIsViewlessTimeseries};
}

Status _parseQueryStatsAndReturnEmptyResult(
    OperationContext* opCtx,
    const Status& status,
    const ClusterAggregate::Namespaces& namespaces,
    AggregateCommandRequest& request,
    const LiteParsedPipeline& liteParsedPipeline,
    boost::optional<ResolvedNamespace> resolvedView,
    boost::optional<AggregateCommandRequest> originalRequest,
    boost::optional<ExplainOptions::Verbosity> verbosity,
    BSONObjBuilder* result,
    std::shared_ptr<IncrementalFeatureRolloutContext> ifrContext = nullptr,
    bool alreadyDesugared = false,
    ResolvedNamespaceMap preResolvedNamespaces = {}) {

    // By forcing the validation checks to be done explicitly, instead of indirectly via a callback
    // function (runAggregateImpl) in runAggregate(...) that gets passed to
    // router.routeWithRoutingContext(...), this code ensures that the router always performs
    // lite parsed pipeline validation. This is critical for $rankFusion and $scoreFusion because
    // both stages are fully desugared by the time they are sent to the shards (meaning they don't
    // contain $rankFusion/$scoreFusion DocumentSources) so the lite parsed pipeline validation
    // performed on the shards will NOT catch any validation errors. Without this explicit check,
    // it's possible for the router.routeWithRoutingContext(...) to error early before the callback
    // function, runAggregateImpl(...), is executed. The catch clause catches the error and
    // execution continues to pipeline parsing and so on. Thus, lite parsed pipeline validation
    // never happens on the sharding node for single shard/sharded cluster with unsharded collection
    // topologies.
    try {
        // As in runAggregateImpl(): validate only the original (pre-desugar) pipeline; an
        // already-desugared resolved-view pipeline contains server-generated internal stages.
        if (!alreadyDesugared) {
            performValidationChecks(opCtx, request, liteParsedPipeline);
        }
    } catch (const ExceptionFor<ErrorCodes::IFRFlagRetry>&) {
        // Let IFRFlagRetry propagate so the outer ClusterAggregate::runAggregate retry loop can
        // disable the flag and reparse the pipeline.
        throw;
    } catch (const DBException& ex) {
        return ex.toStatus();
    }

    const auto hasChangeStream = liteParsedPipeline.hasChangeStream();
    const auto shouldDoFLERewrite = request.getEncryptionInformation().has_value();
    const auto requiresCollationForParsingUnshardedAggregate =
        liteParsedPipeline.requiresCollationForParsingUnshardedAggregate();

    try {
        auto parsedPipeline =
            parsePipelineAndRegisterQueryStats(opCtx,
                                               namespaces,
                                               request,
                                               liteParsedPipeline,
                                               /*cri=*/boost::none,
                                               hasChangeStream,
                                               shouldDoFLERewrite,
                                               requiresCollationForParsingUnshardedAggregate,
                                               resolvedView,
                                               originalRequest,
                                               verbosity,
                                               alreadyDesugared,
                                               std::move(ifrContext),
                                               std::move(preResolvedNamespaces));

        parsedPipeline.pipeline->validateCommon(false);
    } catch (const ExceptionFor<ErrorCodes::NamespaceNotFound>& ex) {
        // Ignore redundant NamespaceNotFound errors.
        LOGV2_DEBUG(8396400,
                    4,
                    "Skipping query stats due to NamespaceNotFound",
                    "status"_attr = ex.toStatus());
    } catch (const ExceptionFor<ErrorCodes::IFRFlagRetry>& ex) {
        // Ignore IFRFlagRetry errors. Since we're on the path to return an empty result, there's no
        // need to retry with IFR flags disabled and collect query stats. Can just return an empty
        // result.
        LOGV2_DEBUG(11943600,
                    4,
                    "Skipping query stats due to IFRFlagRetry when parsing and attempting to "
                    "return empty result",
                    "status"_attr = ex.toStatus());
    }

    // If validation is ok, just return empty result
    appendEmptyResultSetWithStatus(opCtx, namespaces.requestedNss, status, result);
    return Status::OK();
}

Status runAggregateImpl(OperationContext* opCtx,
                        RoutingContext& originalRoutingCtx,
                        ClusterAggregate::Namespaces namespaces,
                        AggregateCommandRequest& req,
                        const LiteParsedPipeline& liteParsedPipeline,
                        const PrivilegeVector& privileges,
                        boost::optional<ResolvedNamespace> resolvedView,
                        boost::optional<AggregateCommandRequest> originalRequest,
                        boost::optional<ExplainOptions::Verbosity> verbosity,
                        BSONObjBuilder* res,
                        std::shared_ptr<IncrementalFeatureRolloutContext> ifrContext = nullptr,
                        bool alreadyDesugared = false,
                        ResolvedNamespaceMap preResolvedNamespaces = {}) {
    const auto pipelineDataSource = sharded_agg_helpers::getPipelineDataSource(liteParsedPipeline);
    if (!originalRoutingCtx.hasNss(namespaces.executionNss) &&
        sharded_agg_helpers::checkIfMustRunOnAllShards(namespaces.executionNss,
                                                       pipelineDataSource)) {
        // Verify that there are shards present in the cluster. We must do this whenever we haven't
        // acquired a routing context and all shards need to be targeted (like $changeStream), in
        // order to immediately return an empty cursor just as other aggregations do when the
        // database does not exist.
        const auto shardIds = Grid::get(opCtx)->shardRegistry()->getAllShardIds(opCtx);
        if (shardIds.empty()) {
            // Return an empty cursor if there are no shards and we need to target all the shards.
            return _parseQueryStatsAndReturnEmptyResult(
                opCtx,
                Status{ErrorCodes::ShardNotFound, "No shards are present in the cluster"},
                namespaces,
                req,
                liteParsedPipeline,
                resolvedView,
                originalRequest,
                verbosity,
                res,
                ifrContext,
                alreadyDesugared,
                std::move(preResolvedNamespaces));
        }
    }

    boost::optional<CollectionRoutingInfoTargeter> collectionTargeter;
    auto& routingCtx = std::invoke([&]() -> RoutingContext& {
        if (originalRoutingCtx.hasNss(namespaces.executionNss)) {
            collectionTargeter = CollectionRoutingInfoTargeter(opCtx, namespaces.executionNss);
            return performTimeseriesTranslationAccordingToRoutingInfo(
                opCtx,
                namespaces.executionNss,
                *collectionTargeter,
                originalRoutingCtx,
                [&](const NamespaceString& tranlatedNss) {
                    namespaces.executionNss = tranlatedNss;
                });
        }
        return originalRoutingCtx;
    });

    // Given that in single shard/sharded cluster unsharded collection scenarios the query doesn't
    // go through retryOnViewError mongos doesn't know it's running against a view, and then it
    // passes the desugared query to the shard, so the shard knows it is running against a view but
    // it doesn't know it used to be $rankFusion/$scoreFusion. This means that we need the request
    // to persist this flag in order to do LiteParsedPipeline validation.
    if (liteParsedPipeline.hasHybridSearchStage()) {
        req.setIsHybridSearch(true);
    }

    // Start with clean `result` and `request` variables this function has been retried due to
    // collection placement changes.
    BSONObjBuilder result;
    AggregateCommandRequest request{req};

    // An already-desugared resolved-view pipeline was validated pre-desugar on the first pass;
    // re-validating would wrongly reject server-generated internal stages (e.g. the
    // kInternal-only $_internalHybridSearch) under the user's client.
    if (!alreadyDesugared) {
        performValidationChecks(opCtx, request, liteParsedPipeline);
    }

    const auto isSharded = [](OperationContext* opCtx, const NamespaceString& nss) {
        // Note that if this decision is stale, and a collection has transitioned from sharded to
        // unsharded, we may uassert on valid pipelines with $out as it cannot output to sharded
        // collections.
        auto swRoutingCtx = getRoutingContextForTxnCmd(opCtx, {nss});

        // If the ns is not found we assume its unsharded. It might be implicitly created as
        // unsharded if this query does writes. An existing collection could also be concurrently
        // sharded in between here and lock acquisition elsewhere reguardless so shardedness still
        // needs to be checked after parsing too.
        if (swRoutingCtx.getStatus() == ErrorCodes::NamespaceNotFound) {
            return false;
        }
        uassertStatusOK(swRoutingCtx.getStatus());
        auto& routingCtx = swRoutingCtx.getValue();
        return routingCtx->getCollectionRoutingInfo(nss).isSharded();
    };

    const auto isExplain = request.getExplain().get_value_or(false);
    const auto hasChangeStream = liteParsedPipeline.hasChangeStream();
    const auto shouldDoFLERewrite = request.getEncryptionInformation().has_value();
    const auto requiresCollationForParsingUnshardedAggregate =
        liteParsedPipeline.requiresCollationForParsingUnshardedAggregate();
    CurOp::get(opCtx)->debug().isChangeStreamQuery = hasChangeStream;

    liteParsedPipeline.verifyIsSupported(opCtx, isSharded, isExplain);

    const auto& involvedNamespaces = liteParsedPipeline.getInvolvedNamespaces();

    const auto& cri = routingCtx.hasNss(namespaces.executionNss)
        ? boost::optional<CollectionRoutingInfo>(
              routingCtx.getCollectionRoutingInfo(namespaces.executionNss))
        : boost::none;

    // Create an RAII object that prints the collection's shard key in the case of a tassert
    // or crash.
    ScopedDebugInfo shardKeyDiagnostics(
        "ShardKeyDiagnostics",
        diagnostic_printers::ShardKeyDiagnosticPrinter{
            (cri && cri->isSharded()) ? cri->getChunkManager().getShardKeyPattern().toBSON()
                                      : BSONObj()});

    // pipelineBuilder will be invoked within AggregationTargeter::make() if and only if it chooses
    // any policy other than "specific shard only".
    auto [pipeline, expCtx] =
        [&]() -> std::tuple<std::unique_ptr<Pipeline>, boost::intrusive_ptr<ExpressionContext>> {
        auto [pipeline, untrackedIsViewlessTimeseries] =
            parsePipelineAndRegisterQueryStats(opCtx,
                                               namespaces,
                                               request,
                                               liteParsedPipeline,
                                               cri,
                                               hasChangeStream,
                                               shouldDoFLERewrite,
                                               requiresCollationForParsingUnshardedAggregate,
                                               resolvedView,
                                               originalRequest,
                                               verbosity,
                                               alreadyDesugared,
                                               std::move(ifrContext),
                                               std::move(preResolvedNamespaces));
        const boost::intrusive_ptr<ExpressionContext>& pipelineCtx = pipeline->getContext();

        // If cri is valueful, then the database definitely exists and the cluster has shards. If
        // the routing table also exists, the collection exists and is tracked in the router role,
        // so it is appropriate to attempt the translation. If any of these conditions are false,
        // then either cri is none or the routing table is absent, and the translation will either
        // be performed in the shard role or the database is nonexistent or the cluster has no
        // shards to execute the query anyway.
        const auto routingTableIsAvailable = cri && cri->hasRoutingTable();
        if (routingTableIsAvailable) {
            // The only supported rewrites are for viewless timeseries collections.
            aggregation_hint_translation::translateIndexHintIfRequired(
                pipelineCtx, cri.get(), request);
            pipeline->performPreOptimizationRewrites(pipelineCtx, cri.get());
        }

        // If the aggregate command supports encrypted collections, do rewrites of the pipeline to
        // support querying against encrypted fields.
        if (shouldDoFLERewrite) {
            if (prepareForFLERewrite(opCtx, request.getEncryptionInformation())) {
                pipeline = processFLEPipelineS(opCtx,
                                               namespaces.executionNss,
                                               request.getEncryptionInformation().value(),
                                               std::move(pipeline));
                request.getEncryptionInformation()->setCrudProcessed(true);
            }
            std::lock_guard<Client> lk(*opCtx->getClient());
            CurOp::get(opCtx)->setShouldOmitDiagnosticInformation(lk, true);
        }

        pipelineCtx->initializeReferencedSystemVariables();

        const bool rawData = request.getRawData().value_or(false);
        const bool timeseriesRewriteDeferredToShard = untrackedIsViewlessTimeseries && !rawData;

        // Untracked viewless timeseries collections must defer their rewrite to a shard unless this
        // is a rawData query, which does not require the rewrite. Otherwise, optimize the pipeline
        // if any of:
        // - We have a valid routing table.
        // - We know the collection's collation.
        // - We have a change stream.
        // - Need to do a FLE rewrite.
        // - It's a collectionless aggregation, and so a collection default collation cannot exist.
        // This is because the results of optimization may depend on knowing the collation.
        // TODO SERVER-81991: Determine whether this is necessary once all unsharded collections are
        // tracked as unsplittable collections in the sharding catalog.
        if (!timeseriesRewriteDeferredToShard &&
            (routingTableIsAvailable || requiresCollationForParsingUnshardedAggregate ||
             hasChangeStream || shouldDoFLERewrite ||
             pipelineCtx->getNamespaceString().isCollectionlessAggregateNS())) {
            pipeline_optimization::optimizePipeline(*pipeline);

            // Validate the pipeline post-optimization.
            const bool alreadyOptimized = true;
            pipeline->validateCommon(alreadyOptimized);
        } else {
            LOGV2_INFO(11800100,
                       "Skipping optimization!",
                       "routingTableIsAvailable"_attr = routingTableIsAvailable,
                       "requiresCollation..."_attr = requiresCollationForParsingUnshardedAggregate,
                       "rawData"_attr = rawData,
                       "timeseriesRewriteDeferredToShard"_attr = timeseriesRewriteDeferredToShard,
                       "hasChangeStream"_attr = hasChangeStream,
                       "shouldDoFLERewrite"_attr = shouldDoFLERewrite,
                       "collectionLess"_attr =
                           pipelineCtx->getNamespaceString().isCollectionlessAggregateNS());
        }

        if (search_helpers::isSearchPipeline(pipeline.get())) {
            // We won't reach this if the whole pipeline passes through with the "specific shard"
            // policy. That's okay since the shard will have access to the entire pipeline to
            // extract accurate bounds.
            auto bounds = extractDocsNeededBounds(*pipeline.get());
            auto searchStage = dynamic_cast<mongo::DocumentSourceSearch*>(pipeline->peekFront());
            tassert(11798700, "Expected DocumentSourceSearch at pipeline front", searchStage);
            searchStage->setDocsNeededBounds(bounds);
        }
        return {std::move(pipeline), pipelineCtx};
    }();

    // Create an RAII object that prints useful information about the ExpressionContext in the case
    // of a tassert or crash.
    ScopedDebugInfo expCtxDiagnostics("ExpCtxDiagnostics",
                                      diagnostic_printers::ExpressionContextPrinter{expCtx});

    auto targeter = cluster_aggregation_planner::AggregationTargeter::make(
        opCtx,
        std::move(pipeline),
        namespaces.executionNss,
        cri,
        pipelineDataSource,
        request.getPassthroughToShard().has_value());

    uassert(
        6487500,
        fmt::format("Cannot use {} with an aggregation that executes entirely on mongos",
                    AggregateCommandRequest::kCollectionUUIDFieldName),
        !request.getCollectionUUID() ||
            targeter.policy !=
                cluster_aggregation_planner::AggregationTargeter::TargetingPolicy::kMongosRequired);

    if (request.getExplain()) {
        explain_common::generateServerInfo(&result);
        explain_common::generateServerParameters(expCtx, &result);
        explain_common::generateQueryKnobs(expCtx, &result);
    }

    // Attach the query settings, and the 'maxTimeMS' resolved from them, to both request objects:
    //   - 'request' is this attempt's local copy (see its construction above) and is what builds
    //     the commands dispatched to the shards;
    //   - 'req' is the caller-owned parameter, which outlives this attempt. If the pipeline fails
    //     with 'CommandOnShardedViewNotSupportedOnMongod' we retrieve the view definition and run
    //     the resolved/expanded request, which must use the same query settings - and by then this
    //     'expCtx' (and 'request') are gone, so 'req' is what carries them into the retry.
    const auto& querySettings = expCtx->getQuerySettings();
    query_settings::applyToShardRequest(request, querySettings, isExplain);
    query_settings::applyToShardRequest(req, querySettings, isExplain);

    // Need to explicitly assign expCtx because lambdas can't capture structured bindings.
    auto status = [&](auto& expCtx) {
        IncludeMetrics remoteMetricsToInclude;
        // Request per-shard CursorMetrics (docsExamined/bytesRead) either when query stats sampling
        // needs them, or for change stream cursors, which aggregate these totals in the
        // AsyncResultsMerger to report the changeStreams.cursor.docsExamined/bytesRead throughput
        // counters on the router.
        const auto& aggOpDebug = CurOp::get(expCtx->getOperationContext())->debug();
        remoteMetricsToInclude.setQueryStats(query_stats::shouldRequestRemoteMetrics(aggOpDebug) ||
                                             aggOpDebug.isChangeStreamQuery);
        boost::optional<query_shape::QueryShapeHash> queryShapeHash =
            CurOp::get(opCtx)->debug().getQueryShapeHash();
        try {
            switch (targeter.policy) {
                case cluster_aggregation_planner::AggregationTargeter::TargetingPolicy::
                    kMongosRequired: {
                    routingCtx.skipValidation();
                    // If this is an explain write the explain output and return.
                    auto expCtx = targeter.pipeline->getContext();
                    if (expCtx->getExplain()) {
                        auto opts = query_shape::SerializationOptions{
                            .verbosity =
                                boost::make_optional(ExplainOptions::Verbosity::kQueryPlanner)};
                        result << "splitPipeline" << BSONNULL << "mongos"
                               << Document{{"host",
                                            prettyHostNameAndPort(expCtx->getOperationContext()
                                                                      ->getClient()
                                                                      ->getLocalPort())},
                                           {"stages", targeter.pipeline->writeExplainOps(opts)}};
                        return Status::OK();
                    }
                    return cluster_aggregation_planner::runPipelineOnMongoS(
                        namespaces,
                        request.getCursor().getBatchSize().value_or(
                            aggregation_request_helper::kDefaultBatchSize),
                        std::move(targeter.pipeline),
                        &result,
                        privileges,
                        remoteMetricsToInclude);
                }

                case cluster_aggregation_planner::AggregationTargeter::TargetingPolicy::kAnyShard: {
                    const bool eligibleForSampling = !request.getExplain();
                    return cluster_aggregation_planner::dispatchPipelineAndMerge(
                        opCtx,
                        routingCtx,
                        std::move(targeter),
                        serializeForPassthrough(expCtx, request, namespaces.executionNss),
                        request.getCursor().getBatchSize().value_or(
                            aggregation_request_helper::kDefaultBatchSize),
                        namespaces,
                        privileges,
                        &result,
                        pipelineDataSource,
                        eligibleForSampling,
                        remoteMetricsToInclude);
                }
                case cluster_aggregation_planner::AggregationTargeter::TargetingPolicy::
                    kSpecificShardOnly: {
                    // Mark expCtx as tailable and await data so CCC behaves accordingly.
                    expCtx->setTailableMode(TailableModeEnum::kTailableAndAwaitData);
                    expCtx->setInRouter(false);

                    uassert(6273801,
                            "per shard cursor pipeline must contain $changeStream",
                            hasChangeStream);

                    ShardId shardId(std::string(request.getPassthroughToShard()->getShard()));

                    return cluster_aggregation_planner::runPipelineOnSpecificShardOnly(
                        expCtx,
                        routingCtx,
                        namespaces,
                        expCtx->getExplain(),
                        filterSystemJsEventsForPassthroughIfNeeded(
                            opCtx,
                            namespaces.executionNss,
                            serializeForPassthrough(expCtx, request, namespaces.executionNss)),
                        privileges,
                        shardId,
                        &result,
                        remoteMetricsToInclude);
                }
            }
            MONGO_UNREACHABLE;
        } catch (const DBException& dbe) {
            return dbe.toStatus();
        }
    }(expCtx);

    if (status.code() != ErrorCodes::CommandOnShardedViewNotSupportedOnMongod &&
        status.code() != ErrorCodes::IFRFlagRetry) {
        // Increment counters and set flags even in case of failed aggregate commands.
        // But for views on a sharded cluster, aggregation runs twice. First execution fails
        // because the namespace is a view, and then it is re-run with resolved view pipeline
        // and namespace. Similar situation applies for IFR flag retries.
        liteParsedPipeline.tickGlobalStageCounters();

        if (expCtx->getServerSideJsConfig().accumulator && _samplerAccumulatorJs.tick()) {
            LOGV2_WARNING(
                8996506,
                "$accumulator is deprecated. For more information, see "
                "https://www.mongodb.com/docs/manual/reference/operator/aggregation/accumulator/");
        }

        if (expCtx->getServerSideJsConfig().function && _samplerFunctionJs.tick()) {
            LOGV2_WARNING(
                8996507,
                "$function is deprecated. For more information, see "
                "https://www.mongodb.com/docs/manual/reference/operator/aggregation/function/");
        }
    }

    if (status.isOK()) {
        updateHostsTargetedMetrics(opCtx, namespaces.executionNss, cri, involvedNamespaces);
        if (expCtx->getExplain()) {
            explain_common::generateQueryShapeHash(expCtx->getOperationContext(), &result);
            // Add 'command' object to explain output. If this command was done as passthrough, it
            // will already be there.
            if (targeter.policy !=
                cluster_aggregation_planner::AggregationTargeter::kSpecificShardOnly) {
                explain_common::appendIfRoom(
                    serializeForPassthrough(expCtx, request, namespaces.requestedNss).toBson(),
                    "command",
                    &result);
            }
            collectQueryStatsMongos(opCtx,
                                    std::move(CurOp::get(opCtx)->debug().getQueryStatsInfo().key));
        }

        // Populate `result` and `req` once we know this function is not going to be implicitly
        // retried by the CollectionRouter.
        res->appendElementsUnique(result.done());
        req = request;
    }

    return status;
}

ResolvedNamespace chainViews(boost::optional<ResolvedNamespace> currentView,
                             const ResolvedNamespace& newView) {
    // Multiple view kickbacks can occur if the collection changes after the first view
    // kickback. If we already have a resolved view, we must compose the two resolved
    // pipelines to avoid losing the pipeline accumulated from the first kickback.
    if (!currentView) {
        return newView;
    }

    // Compose the two pipelines.
    std::vector<BSONObj> composedPipeline = newView.getBsonPipeline();
    const std::vector<BSONObj>& toPrepend = currentView->getBsonPipeline();
    composedPipeline.insert(composedPipeline.end(), toPrepend.begin(), toPrepend.end());

    // All views seen during the resolution will have the same collation, so we can just use the
    // current view's collation.
    // We will only ever have 1 timeseries view per aggregation and it is guaranteed to be the last
    // view resolved, since it is internally created.
    // TODO SERVER-111172: Remove this timeseries specific handling after 9.0 is LTS.
    return ResolvedNamespace(
        newView.getNamespace(),
        newView.getResolvedNamespace(),
        std::move(composedPipeline),
        currentView->getDefaultCollation(),
        ResolvedNamespaceViewOptions{.timeseriesMetadata = newView.getTimeseriesViewMetadata()});
}


}  // namespace


Status ClusterAggregate::runAggregate(OperationContext* opCtx,
                                      const Namespaces& namespaces,
                                      AggregateCommandRequest& request,
                                      const PrivilegeVector& privileges,
                                      boost::optional<ExplainOptions::Verbosity> verbosity,
                                      BSONObjBuilder* result,
                                      std::string_view comment) {
    return runAggregate(
        opCtx, namespaces, request, {request}, privileges, verbosity, result, comment);
}

void makeEOFExplainResult(OperationContext* opCtx,
                          const ClusterAggregate::Namespaces& namespaces,
                          AggregateCommandRequest& request,
                          const LiteParsedPipeline& liteParsedPipeline,
                          boost::optional<ExplainOptions::Verbosity> verbosity,
                          BSONObjBuilder* result,
                          std::shared_ptr<IncrementalFeatureRolloutContext> ifrContext) {
    BSONObjBuilder queryPlannerBob(result->subobjStart("queryPlanner"));
    queryPlannerBob.append("namespace",
                           NamespaceStringUtil::serialize(namespaces.requestedNss,
                                                          SerializationContext::stateDefault()));

    BSONObjBuilder winningPlanBob(queryPlannerBob.subobjStart("winningPlan"));
    winningPlanBob.append("stage", "EOF");
    winningPlanBob.appendNumber("planNodeId", 1);
    winningPlanBob.append("type", eof_node::typeStr(eof_node::EOFType::NonExistentNamespace));
    winningPlanBob.doneFast();
    queryPlannerBob.doneFast();

    auto expCtx =
        makeExpressionContext(opCtx,
                              request,
                              /*cri=*/boost::none,
                              namespaces.executionNss,
                              namespaces.requestedNss,
                              BSONObj(), /* collation obj */
                              /*uuid=*/boost::none,
                              resolveInvolvedNamespaces(liteParsedPipeline.getInvolvedNamespaces()),
                              liteParsedPipeline.hasChangeStream(),
                              verbosity,
                              ExpressionContextCollationMatchesDefault::kYes,
                              std::move(ifrContext));

    auto pipeline = Pipeline::parseFromLiteParsed(liteParsedPipeline, expCtx);

    query_shape::DeferredQueryShape deferredShape{[&]() {
        return shape_helpers::tryMakeShape<query_shape::AggCmdShape>(
            request,
            namespaces.executionNss,
            liteParsedPipeline.getInvolvedNamespaces(),
            *pipeline,
            expCtx);
    }};
    auto queryShapeHash = CurOp::get(opCtx)->debug().ensureQueryShapeHash(
        opCtx, [&]() { return shape_helpers::computeQueryShapeHash(expCtx, deferredShape); });

    // Resolve the query settings for this operation. The regular resolution point in
    // 'runAggregateImpl' is never reached on this path, and serializing the explain output below
    // reads knobs that query settings may override.
    query_settings::QuerySettingsService::get(opCtx).initializeSettingsForQuery(
        expCtx, queryShapeHash, request.getQuerySettings());

    explain_common::generateQueryShapeHash(opCtx, result);
    explain_common::generateServerInfo(result);
    explain_common::generateServerParameters(expCtx, result);
    explain_common::generateQueryKnobs(expCtx, result);
    explain_common::appendIfRoom(
        serializeForPassthrough(expCtx, request, namespaces.requestedNss).toBson(),
        "command",
        result);
}

namespace {
struct RetryState {
    // Information about the view that the top-level pipeline is running against.
    // This is not populated until after a shard throws the CommandOnShardedViewNotSupportedOnMongod
    // exception.
    boost::optional<ResolvedNamespace> resolvedView;
    // A set containing IFR flags that should be disabled via the IFRFlagRetry kickback exception
    // retry loop.
    stdx::unordered_set<IncrementalRolloutFeatureFlag*> ifrFlagsToDisableOnRetries;
    // The original AggregateCommandRequest passed to runAggregate(). Not set until a shard throws
    // the CommandOnShardedViewNotSupportedOnMongod, as it is mostly used for search-on-views.
    boost::optional<AggregateCommandRequest> originalRequest;
    // The set of namespaces to run the aggregate command on. This gets updated upon view retries to
    // reflect the actual execution namespace.
    ClusterAggregate::Namespaces currentNamespaces;
    // Tracks whether the LiteParsedPipeline that we are going to run the aggregate command against
    // has already been desugared or not.
    bool alreadyDesugared = false;
    // The result of view resolution - contains a map containing all views resolved by the shard.
    ResolvedNamespaceMap preResolvedNamespaces;

    void reset(const ClusterAggregate::Namespaces& initialNamespaces, bool initAlreadyDesugared) {
        resolvedView = boost::none;
        preResolvedNamespaces.clear();
        originalRequest = boost::none;
        currentNamespaces = initialNamespaces;
        alreadyDesugared = initAlreadyDesugared;
    }
};

PipelineResolver::MongosViewRequestResult buildResolvedViewAggregateRequest(
    RetryState& state,
    AggregateCommandRequest& request,
    OperationContext* opCtx,
    const ClusterAggregate::Namespaces& namespaces,
    boost::optional<ExplainOptions::Verbosity> verbosity,
    std::shared_ptr<IncrementalFeatureRolloutContext> ifrContext) {
    if (!state.resolvedView && state.preResolvedNamespaces.empty()) {
        // We don't know if we have a view yet. Use the original command request.
        return PipelineResolver::MongosViewRequestResult(request, boost::none);
    }

    // We have either a top-level view (state.resolvedView) or a transitive sub-pipeline view
    // closure (state.preResolvedNamespaces) shipped back from a sentinel-primary kickback, or
    // both. Build a new resolved request that handles whichever combination is present, including
    // special cases for mongot pipelines, timeseries views, and invoking bindResolvedNamespace()
    // for extension stages.
    PipelineResolver::MongosPipelineHelpers helpers{makeExpressionContext,
                                                    resolveInvolvedNamespaces};

    const auto& requestForResolution = state.originalRequest.value_or(request);
    auto resolved = PipelineResolver::buildResolvedMongosViewRequest(opCtx,
                                                                     requestForResolution,
                                                                     state.resolvedView,
                                                                     namespaces.requestedNss,
                                                                     verbosity,
                                                                     ifrContext,
                                                                     helpers,
                                                                     state.preResolvedNamespaces);

    state.alreadyDesugared = resolved.liteParsedPipeline.has_value();

    if (state.resolvedView) {
        state.currentNamespaces.executionNss = state.resolvedView->getResolvedNamespace();
        uassert(
            ErrorCodes::OptionNotSupportedOnView,
            "$rankFusion and $scoreFusion are unsupported on timeseries collections",
            !(state.resolvedView->isTimeseries() && state.originalRequest->getIsHybridSearch()));
    }
    return resolved;
}

boost::optional<LiteParsedPipeline> maybeRebuildLiteParsedPipelineForRetry(
    const RetryState& state,
    AggregateCommandRequest& request,
    boost::optional<LiteParsedPipeline> userLPP,
    OperationContext* opCtx,
    std::shared_ptr<IncrementalFeatureRolloutContext> ifrContext) {
    bool isRetrying = !state.ifrFlagsToDisableOnRetries.empty() || state.resolvedView ||
        !state.preResolvedNamespaces.empty();
    if (!isRetrying) {
        return boost::none;
    }
    // If IFR flags changed or there is a view, we must reparse the LiteParsedPipeline from the
    // request such that we use the correct parsers/updated namespaces.

    if (userLPP) {
        return userLPP;
    }

    return LiteParsedPipeline(
        request, false, LiteParserOptions{.ifrContext = ifrContext, .opCtx = opCtx});
}

// Schedules `flag` to be disabled on the next retry iteration and clears any partially-built
// result.
void disableIfrFlagAndResetResult(IncrementalRolloutFeatureFlag* flag,
                                  RetryState& state,
                                  BSONObjBuilder* result) {
    state.ifrFlagsToDisableOnRetries.insert(flag);
    result->resetToEmpty();
}

bool needsCollectionRouter(const LiteParsedPipeline& lpp, const RetryState& state) {
    const auto pipelineDataSource = sharded_agg_helpers::getPipelineDataSource(lpp);
    return (pipelineDataSource == PipelineDataSource::kNormal &&
            !sharded_agg_helpers::checkIfMustRunOnAllShards(state.currentNamespaces.executionNss,
                                                            pipelineDataSource));
}

void handleViewKickback(
    const ExceptionFor<ErrorCodes::CommandOnShardedViewNotSupportedOnMongod>& ex,
    RetryState& state,
    OperationContext* opCtx,
    const NamespaceString& requestedNss,
    const std::shared_ptr<IncrementalFeatureRolloutContext>& ifrContext,
    BSONObjBuilder* result) {
    CurOpFailpointHelpers::waitWhileFailPointEnabled(
        &hangBeforeRetryingAggregateAfterViewKickback,
        opCtx,
        "hangBeforeRetryingAggregateAfterViewKickback");

    tassert(12941000,
            "Expected a non-null IncrementalFeatureRolloutContext when handling a view kickback",
            ifrContext);

    if (auto txnRouter = TransactionRouter::get(opCtx)) {
        txnRouter.onViewResolutionError(opCtx, requestedNss);
    }

    // When the featureFlagExtensionsInsideHybridSearch IFR flag is on, the
    // shard discovers that any involved namespace is a view and performs proactive
    // involved-namespace resolution, sending back a single ResolvedView containing all view
    // resolution information.
    // TODO SERVER-121094 Remove when feature flag is removed.
    auto kickedBackView = ex.extraInfo<ResolvedNamespace>();
    const bool hybridSearchFlagEnabled =
        ifrContext->getSavedFlagValue(feature_flags::gFeatureFlagExtensionsInsideHybridSearch);

    bool foundNewViewEntry = false;
    if (hybridSearchFlagEnabled && !kickedBackView->getAdditionalResolvedNamespaces().empty()) {
        for (const auto& rn : kickedBackView->getAdditionalResolvedNamespaces()) {
            auto it = state.preResolvedNamespaces.find(rn.getNamespace());
            if (it == state.preResolvedNamespaces.end()) {
                foundNewViewEntry = true;
                auto [insertedIt, _] = state.preResolvedNamespaces.emplace(rn.getNamespace(), rn);
                insertedIt->second.setLiteParserOptions(std::make_shared<LiteParserOptions>(
                    LiteParserOptions{.ifrContext = ifrContext, .opCtx = opCtx}));
            } else {
                // Already had an entry for this namespace; treat as a non-progressing
                // re-kickback for this entry. Keep the existing entry to preserve any
                // earlier work.
            }
        }
    }

    ScopeGuard resetResult([result]() { result->resetToEmpty(); });

    // TODO SERVER-121094 Remove hybrid search flag check when feature flag is removed.
    if (hybridSearchFlagEnabled && kickedBackView->hasSentinelPrimary()) {
        uassert(12451400,
                "Aggregation kickback from shard did not converge: the proactive "
                "involved-namespace resolution closure was already known on mongos, "
                "so retrying would re-trigger the same kickback. This typically means "
                "the request was not rewritten between retries.",
                foundNewViewEntry);
        return;
    }

    // Legacy single-view kickback path: save the resolved view in the state so the next
    // retry iteration rewrites the pipeline to run against the view's backing namespace.
    state.resolvedView = chainViews(std::move(state.resolvedView), *kickedBackView);

    // Pre-disable mongot extensions for views. This is an optimization, because we know
    // these extensions are not eligible to run on views. If we do not implement this
    // optimization, we will eventually throw the IFR flag kickback retry and end up
    // restarting ClusterAggregate again.
    // TODO SERVER-121094 Remove when feature flag is removed.
    if (!hybridSearchFlagEnabled) {
        if (ifrContext->getSavedFlagValue(feature_flags::gFeatureFlagVectorSearchExtension)) {
            state.ifrFlagsToDisableOnRetries.insert(
                &feature_flags::gFeatureFlagVectorSearchExtension);
        }
        if (ifrContext->getSavedFlagValue(feature_flags::gFeatureFlagSearchExtension)) {
            state.ifrFlagsToDisableOnRetries.insert(&feature_flags::gFeatureFlagSearchExtension);
        }
    }
}

void handleIFRFlagRetry(const ExceptionFor<ErrorCodes::IFRFlagRetry>& ex,
                        RetryState& state,
                        OperationContext* opCtx,
                        const ClusterAggregate::Namespaces& namespaces,
                        bool alreadyDesugared,
                        BSONObjBuilder* result) {
    auto retryInfo = ex.extraInfo<IFRFlagRetryInfo>();
    tassert(13248905, "IFR retry is missing its IFRFlagRetryInfo", retryInfo);
    std::string_view disabledFlagName = retryInfo->getDisabledFlagName();
    auto* flag = IncrementalRolloutFeatureFlag::findByName(disabledFlagName);
    tassert(13248902,
            str::stream() << "IFR retry referenced an unknown feature flag: " << disabledFlagName,
            flag);

    disableIfrFlagAndResetResult(flag, state, result);

    // Restart from scratch: discard every piece of view resolution state accumulated by previous
    // attempts so that the next attempt re-runs the user's original request, with the offending
    // flag(s) disabled, as if it were the first attempt.
    state.reset(namespaces, alreadyDesugared);

    // We are abandoning this attempt and re-planning the pipeline from scratch, so every
    // participant the attempt enrolled has to be aborted and dropped.
    if (auto txnRouter = TransactionRouter::get(opCtx)) {
        txnRouter.onViewResolutionError(opCtx, namespaces.requestedNss);
    }
}
}  // namespace

Status ClusterAggregate::runAggregate(OperationContext* opCtx,
                                      const Namespaces& namespaces,
                                      AggregateCommandRequest& request,
                                      const LiteParsedPipeline& liteParsedPipeline,
                                      const PrivilegeVector& privileges,
                                      boost::optional<ExplainOptions::Verbosity> verbosity,
                                      BSONObjBuilder* result,
                                      std::string_view comment,
                                      bool alreadyDesugared) {
    // Source the per-operation IFRContext from the opCtx
    auto ifrContext = IncrementalFeatureRolloutContext::get(opCtx);

    RetryState retryState;
    retryState.currentNamespaces = namespaces;
    retryState.alreadyDesugared = alreadyDesugared;

    // Main retry body.
    auto body = [&](RetryState& state) -> Status {
        // Disable any IFR flags accumulated from previous retries.
        for (auto* ifrFlag : state.ifrFlagsToDisableOnRetries) {
            ifrContext->disableFlag(*ifrFlag);
        }

        // If we have a resolved view, build the resolved aggregate request from the view.
        auto [currentRequest, userLPP] = buildResolvedViewAggregateRequest(
            state, request, opCtx, namespaces, verbosity, ifrContext);

        // Sync the modified `currentRequest` back to the original request on scope exit (only after
        // the first attempt). This has the side effect of syncing PQS that were applied via
        // `runAggregateImpl` back to the original request.
        //
        // We only sync back on the first attempt because on the second retry and each subsequent
        // retry, `currentRequest` may contain the updated namespaces/pipeline/metadata for running
        // on a view.
        ScopeGuard syncRequestOnExit([&] {
            if (!state.originalRequest) {
                state.originalRequest = currentRequest;
            }
        });

        LiteParsedPipeline liteParsedToUse = maybeRebuildLiteParsedPipelineForRetry(
                                                 state, currentRequest, userLPP, opCtx, ifrContext)
                                                 .value_or(liteParsedPipeline);

        // Check if we need a CollectionRouter.
        const bool requiresCollectionRouter = needsCollectionRouter(liteParsedToUse, state);
        if (!requiresCollectionRouter) {
            RoutingContext emptyRoutingCtx{opCtx, std::vector<NamespaceString>{}};
            Status status = runAggregateImpl(opCtx,
                                             emptyRoutingCtx,
                                             state.currentNamespaces,
                                             currentRequest,
                                             liteParsedToUse,
                                             privileges,
                                             state.resolvedView,
                                             state.originalRequest,
                                             verbosity,
                                             result,
                                             ifrContext,
                                             state.alreadyDesugared,
                                             state.preResolvedNamespaces);
            // Throw all errors so the outer retry loop can handle any retryable errors
            // accordingly, or capture any non-retryable errors.
            uassertStatusOK(status);
            return status;
        }

        // Use CollectionRouter with routing context.
        sharding::router::CollectionRouter router(opCtx, state.currentNamespaces.executionNss);

        Status aggregationStatus = Status::OK();

        // Routes the command to the correct shard. This lambda should throw any error and otherwise
        // return an OK status.
        auto routingBody = [&](OperationContext* opCtx, RoutingContext& routingCtx) {
            // For a sharded time-series collection, the routing is based on both routing table
            // and the bucketMaxSpanSeconds value. We need to make sure we use the
            // bucketMaxSpanSeconds of the same version as the routing table, instead of the one
            // attached in the view error. This way the shard versioning check can correctly
            // catch stale routing information.
            //
            // In addition, we should be sure to remove the 'usesExtendedRange' value from the
            // unpack stage, since the value on the target shard may be different.
            //
            // TODO SERVER-111172: Remove this timeseries specific handling after 9.0 is LTS.
            //
            // Note: this logic only needs to run for view-ful timeseries collections
            // but not viewless. There are two main cases to handle here inside
            // 'patchPipelineForTimeseriesQuery'; altering the 'bucketMaxSpanSeconds' field
            // and the altering the 'usesExtendedRange' field on the $_internalUnpackBucket
            // stage. These fields need to be altered for different reasons, but for both the
            // possibility for their incorrect value at this point in the retry loop stems from
            // them being set on the primary shard that is, for one reason or another, not
            // correct here back in the router. Viewless timeseries avoids this kickback loop
            // between the router and primary shard, and the possibility for these cases thus
            // does not arise.

            // If the pipeline was patched for timeseries, we need to recreate the
            // LiteParsedPipeline from the patched request, because the original
            // LiteParsedPipeline holds views into the old BSONObjs which were destroyed
            // when setPipeline was called. See the comment in lite_parsed_pipeline.h about
            // BSONElement lifetime requirements.
            if (state.currentNamespaces.executionNss.isTimeseriesBucketsCollection() &&
                state.resolvedView) {
                const TypeCollectionTimeseriesFields* timeseriesFields = [&]() {
                    const auto& cri =
                        routingCtx.getCollectionRoutingInfo(state.currentNamespaces.executionNss);
                    if (cri.isSharded()) {
                        return cri.getChunkManager().getTimeseriesFields().get_ptr();
                    }
                    return static_cast<const TypeCollectionTimeseriesFields*>(nullptr);
                }();

                const auto patchedPipeline =
                    patchPipelineForTimeSeriesQuery(currentRequest.getPipeline(), timeseriesFields);
                currentRequest.setPipeline(patchedPipeline);

                // Recreate LiteParsedPipeline from the newly patched request.
                liteParsedToUse =
                    LiteParsedPipeline(currentRequest,
                                       false,
                                       LiteParserOptions{.ifrContext = ifrContext, .opCtx = opCtx});
            }

            try {
                aggregationStatus = runAggregateImpl(opCtx,
                                                     routingCtx,
                                                     state.currentNamespaces,
                                                     currentRequest,
                                                     liteParsedToUse,
                                                     privileges,
                                                     state.resolvedView,
                                                     state.originalRequest,
                                                     verbosity,
                                                     result,
                                                     ifrContext,
                                                     state.alreadyDesugared,
                                                     state.preResolvedNamespaces);

                // If aggregation returned an error, propagate it immediately so the outer retry
                // loop can handle it.
                uassertStatusOK(aggregationStatus);
            } catch (const ExceptionFor<ErrorCodes::ShardNotFound>& ex) {
                // A set 'verbosity' means explain. Rethrow so the router can retry explains and
                // reads.
                if (verbosity || !liteParsedToUse.endsWithWriteStage()) {
                    throw;
                }
                // Do not retry ShardNotFound for a pipeline ending in $out or $merge: we do not
                // know whether the shard has already performed writes.
                aggregationStatus =
                    Status(ErrorCodes::QueryPlanKilled, ex.toStatus().reason())
                        .withContext("Cannot retry the aggregation because a shard was not found");
                uassertStatusOK(aggregationStatus);
            }
            return Status::OK();
        };

        // We need to distinguish whether an error came from the router.routeWithRoutingContext
        // (refresh loop), or the runAggregate (aggregate command). Therefore, we need to implement
        // an extra try/catch loop here, such that we catch any non-retryable errors and compare
        // them to the status returned by the aggregation (rather than just uasserting that the
        // router.routeWithRoutingContext call succeeds).
        //
        // If aggregation fails with a retryable error, the routing infrastructure will catch and
        // rethrow it. We should catch and rethrow it here, so that the outer retry loop can pick it
        // up.
        //
        // If the aggregation fails with a non-retryable error (which will be thrown
        // via uassertStatusOK), the routing infrastructure will catch and rethrow it. Therefore,
        // when the aggregation fails, `finalStatus` and `aggregationStatus` will be equal.
        Status finalStatus = [&]() -> Status {
            try {
                return router.routeWithRoutingContext(comment, routingBody);
            } catch (const ExceptionFor<ErrorCodes::NamespaceNotFound>& ex) {
                if (verbosity.has_value()) {
                    // Build an EOF explain result for explained aggregations
                    // targeting non-existent databases.
                    makeEOFExplainResult(opCtx,
                                         namespaces,
                                         request,
                                         liteParsedPipeline,
                                         verbosity,
                                         result,
                                         std::move(ifrContext));
                    return Status::OK();
                }
                return ex.toStatus();
            } catch (const ExceptionFor<ErrorCodes::CommandOnShardedViewNotSupportedOnMongod>&) {
                // Rethrow view errors so the outer retry loop can handle them.
                throw;
            } catch (const ExceptionFor<ErrorCodes::IFRFlagRetry>&) {
                // Rethrow IFR errors so the outer retry loop can handle them.
                throw;
            } catch (const DBException& ex) {
                // Capture the exception so we can check if it is a routing-only refresh error
                // gracefully below.
                return ex.toStatus();
            }
        }();

        // Error handling for exceptions raised by the refresh loop.
        // We can infer this by comparing the 2 status received:
        // - a failed finalStatus might be either an error from the refresh loop or from the
        //   aggregate command
        // - a failed aggregationStatus can only be from the aggregate command (note this includes
        //   StaleDb and StaleConfig, plus CommandOnShardedViewNotSupportedOnMongod and
        //   IFRFlagRetry)
        // A refresh error is calculated as follows:
        // - the finalStatus fails but the aggregation doesn't
        // - both finalStatus and aggregationStatus fails, but they are different
        bool isRefreshError =
            !finalStatus.isOK() && (aggregationStatus.isOK() || aggregationStatus != finalStatus);

        if (isRefreshError) {
            uassert(CollectionUUIDMismatchInfo(currentRequest.getDbName(),
                                               *currentRequest.getCollectionUUID(),
                                               std::string{currentRequest.getNamespace().coll()},
                                               boost::none),
                    "Database does not exist",
                    finalStatus != ErrorCodes::NamespaceNotFound ||
                        !currentRequest.getCollectionUUID());

            if (liteParsedToUse.startsWithCollStats()) {
                uassertStatusOKWithContext(finalStatus,
                                           "Unable to retrieve information for $collStats stage");
            }

            // $merge is the only stage that requires to report specifically NamespaceNotFound,
            // instead of returning an empty batch with status ok.
            if (finalStatus == ErrorCodes::NamespaceNotFound &&
                liteParsedToUse.endsWithMergeStage()) {
                return finalStatus;
            }

            // Return an empty cursor with the given status.
            return _parseQueryStatsAndReturnEmptyResult(opCtx,
                                                        finalStatus,
                                                        state.currentNamespaces,
                                                        currentRequest,
                                                        liteParsedToUse,
                                                        state.resolvedView,
                                                        state.originalRequest,
                                                        verbosity,
                                                        result,
                                                        ifrContext,
                                                        state.alreadyDesugared,
                                                        state.preResolvedNamespaces);
        }

        // Return the final status (either from routing or aggregation).
        return finalStatus;
    };

    auto onViewError =
        [&](const ExceptionFor<ErrorCodes::CommandOnShardedViewNotSupportedOnMongod>& ex,
            RetryState& state) {
            handleViewKickback(ex, state, opCtx, namespaces.requestedNss, ifrContext, result);
        };

    auto onIFRError = [&](const ExceptionFor<ErrorCodes::IFRFlagRetry>& ex, RetryState& state) {
        handleIFRFlagRetry(ex, state, opCtx, namespaces, alreadyDesugared, result);
    };

    // The 'ChangeStreamEndOfTransactionBackfillRequired' kickback is not handled here: a v2 router
    // change stream opens its shard cursors with batch size 0, so the first batch is always empty
    // and no control event is read. 'ClusterFind::runGetMore' handles it on getMore.
    try {
        return retryOnWithState(
            "ClusterAggregate::runAggregate",
            std::move(retryState),
            kMaxViewRetries,
            body,
            makeErrorHandler<ErrorCodes::CommandOnShardedViewNotSupportedOnMongod>(onViewError),
            makeErrorHandler<ErrorCodes::IFRFlagRetry>(onIFRError));
    } catch (const DBException& ex) {
        // Capture any exception that makes it out of the retry loop to nicely wrap it in a Status
        // for the caller.
        // We reach this branch when a retry loop runs out of max retries, or when a non-retriable
        // error is thrown.
        return ex.toStatus();
    }
}

Status ClusterAggregate::runAggregateWithRoutingCtx(
    OperationContext* opCtx,
    RoutingContext& routingCtx,
    const ClusterAggregate::Namespaces& namespaces,
    AggregateCommandRequest& request,
    const LiteParsedPipeline& liteParsedPipeline,
    const PrivilegeVector& privileges,
    boost::optional<ResolvedNamespace> resolvedView,
    boost::optional<AggregateCommandRequest> originalRequest,
    boost::optional<ExplainOptions::Verbosity> verbosity,
    BSONObjBuilder* result,
    bool alreadyDesugared) {
    // Source the per-operation IFRContext from the opCtx.
    auto ifrContext = IncrementalFeatureRolloutContext::get(opCtx);

    // The caller derived this aggregation from another command (a count, distinct or find over a
    // viewless timeseries collection) and translated the namespaces of 'routingCtx' in order to do
    // so, so the aggregation has to execute against that same routing table.
    RetryState retryState;
    retryState.currentNamespaces = namespaces;
    retryState.alreadyDesugared = alreadyDesugared;

    auto body = [&](RetryState& state) -> Status {
        // Disable the IFR flags accumulated by previous attempts, as 'runAggregate()' does.
        for (auto* ifrFlag : state.ifrFlagsToDisableOnRetries) {
            ifrContext->disableFlag(*ifrFlag);
        }

        const LiteParsedPipeline liteParsedToUse =
            maybeRebuildLiteParsedPipelineForRetry(
                state, request, /*userLPP=*/boost::none, opCtx, ifrContext)
                .value_or(liteParsedPipeline);

        // 'request' is deliberately reused across attempts rather than copied per attempt.
        // 'runAggregateImpl()' runs against its own copy, and the only state it writes back here is
        // query settings it resolved - which is idempotent, and which subsequent attempts
        // should reuse rather than re-resolve. Unlike 'ClusterAggregate::runAggregate()' there is
        // no per-attempt request to build, because this entry point never resolves a view.
        auto status = runAggregateImpl(opCtx,
                                       routingCtx,
                                       state.currentNamespaces,
                                       request,
                                       liteParsedToUse,
                                       privileges,
                                       resolvedView,
                                       originalRequest,
                                       verbosity,
                                       result,
                                       ifrContext,
                                       state.alreadyDesugared,
                                       state.preResolvedNamespaces);

        // Throw so that a kickback reported as a Status is retried too.
        uassertStatusOK(status);
        return status;
    };

    auto onIFRError = [&](const ExceptionFor<ErrorCodes::IFRFlagRetry>& ex, RetryState& state) {
        handleIFRFlagRetry(ex, state, opCtx, namespaces, alreadyDesugared, result);
    };

    try {
        return retryOnWithState("ClusterAggregate::runAggregateWithRoutingCtx",
                                std::move(retryState),
                                kDefaultMaxRetries,
                                body,
                                makeErrorHandler<ErrorCodes::IFRFlagRetry>(onIFRError));
    } catch (const DBException& ex) {
        return ex.toStatus();
    }
}

Status ClusterAggregate::retryOnViewOrIFRKickbackError(
    OperationContext* opCtx,
    const AggregateCommandRequest& request,
    const std::variant<ResolvedNamespace, IFRFlagRetryInfo>& errInfo,
    const NamespaceString& requestedNss,
    const PrivilegeVector& privileges,
    boost::optional<ExplainOptions::Verbosity> verbosity,
    BSONObjBuilder* result) {
    // Source the per-operation IFRContext from the opCtx.
    auto ifrContext = IncrementalFeatureRolloutContext::get(opCtx);
    result->resetToEmpty();

    if (auto txnRouter = TransactionRouter::get(opCtx)) {
        txnRouter.onViewResolutionError(opCtx, requestedNss);
    }

    // If this is an IFR retry, pre-disable the flag.
    if (std::holds_alternative<IFRFlagRetryInfo>(errInfo)) {
        const auto& ifrInfo = std::get<IFRFlagRetryInfo>(errInfo);
        std::string_view disabledFlagName = ifrInfo.getDisabledFlagName();
        auto* flag = IncrementalRolloutFeatureFlag::findByName(disabledFlagName);
        tassert(13248901,
                str::stream() << "IFR retry referenced an unknown feature flag: "
                              << disabledFlagName,
                flag);
        ifrContext->disableFlag(*flag);

        // For IFR retries, just call runAggregate with the original request.
        auto mutableRequest = request;
        return runAggregate(opCtx,
                            Namespaces{requestedNss, requestedNss},
                            mutableRequest,
                            privileges,
                            verbosity,
                            result,
                            "ClusterAggregate::retryOnViewOrIFRKickbackError"sv);
    }

    // For view retries, we need to build the resolved request before calling runAggregate.
    const auto& resolvedView = std::get<ResolvedNamespace>(errInfo);
    PipelineResolver::MongosPipelineHelpers helpers{makeExpressionContext,
                                                    resolveInvolvedNamespaces};

    // Build the resolved request.
    auto resolved = PipelineResolver::buildResolvedMongosViewRequest(
        opCtx, request, resolvedView, requestedNss, verbosity, ifrContext, helpers, {});

    // When view resolution returns a LiteParsedPipeline, the resolved pipeline has already been
    // desugared. Thread it and the 'alreadyDesugared' signal through so runAggregate does not
    // re-validate the resolved pipeline under the external client, which would reject
    // server-generated internal stages.
    const bool alreadyDesugared = resolved.liteParsedPipeline.has_value();
    LiteParsedPipeline liteParsedPipeline = alreadyDesugared
        ? std::move(*resolved.liteParsedPipeline)
        : LiteParsedPipeline(resolved.resolvedRequest);

    return runAggregate(opCtx,
                        Namespaces{requestedNss, resolvedView.getResolvedNamespace()},
                        resolved.resolvedRequest,
                        liteParsedPipeline,
                        privileges,
                        verbosity,
                        result,
                        "ClusterAggregate::retryOnViewOrIFRKickbackError"sv,
                        alreadyDesugared);
}

StatusWith<CursorResponse> ClusterAggregate::rebuildChangeStreamForBackfill(
    OperationContext* opCtx,
    const BSONObj& originatingCommand,
    const PrivilegeVector& privileges,
    Timestamp backfillFrom,
    const BSONObj& resumeToken,
    CursorId forcedCursorId) {
    auto request = aggregation_request_helper::parseFromBSON(
        originatingCommand, boost::none, boost::none, SerializationContext::stateDefault());

    // Authorize the internal-only 'backfillingStartAtOperationTime' field added below for this
    // rebuild; the decoration is scoped to this getMore, so consumer input is still rejected.
    auto& rebuildState = change_stream::kEndOfTransactionRebuildState(opCtx);
    // Restore these on every exit path so the nested rebuild cannot leave the decoration set for
    // the rest of the getMore. 'rebuildCount' is untouched: the caller sets and reads it back.
    const bool previousRebuildInProgress = rebuildState.rebuildInProgress;
    const bool previousRebuildInGetMore = rebuildState.rebuildInGetMore;
    const BSONObj previousOriginatingCommand = rebuildState.originatingCommand;
    ScopeGuard restoreRebuildState([&rebuildState,
                                    previousRebuildInProgress,
                                    previousRebuildInGetMore,
                                    previousOriginatingCommand] {
        rebuildState.rebuildInProgress = previousRebuildInProgress;
        rebuildState.rebuildInGetMore = previousRebuildInGetMore;
        rebuildState.originatingCommand = previousOriginatingCommand;
    });

    rebuildState.rebuildInProgress = true;
    // The nested aggregate must not record query stats; the enclosing getMore records them once.
    rebuildState.rebuildInGetMore = true;
    // The getMore's op description is the getMore document, so record the original aggregate
    // command for the replacement cursor's originating command.
    rebuildState.originatingCommand = originatingCommand;

    // Rebuild from 'backfillFrom' while suppressing events before the client's current resume
    // position, so nothing already delivered is re-emitted. Unlike the aggregate-path retry, a
    // getMore rebuild always has the resume token and never re-resolves a later "now".
    change_stream::setBackfillingStartOnChangeStreamStage(request, backfillFrom, resumeToken);

    // The rebuilt stream is read via getMore, so request an empty initial batch.
    auto cursor = request.getCursor();
    cursor.setBatchSize(0);
    request.setCursor(cursor);

    // Preserve the cursor id the client already knows.
    setForcedCursorId(opCtx, forcedCursorId);
    // Clear the override on every exit path so a stale one cannot be picked up by a later
    // registration on the same operation context.
    ScopeGuard clearForcedCursorIdGuard([opCtx] { clearForcedCursorId(opCtx); });

    BSONObjBuilder result;
    auto status = runAggregate(opCtx,
                               Namespaces{request.getNamespace(), request.getNamespace()},
                               request,
                               privileges,
                               boost::none,
                               &result,
                               "ClusterAggregate::rebuildChangeStreamForBackfill"sv);
    if (!status.isOK()) {
        return status;
    }

    // Force an empty, already-closed result, as when the rebuilt namespace or shard is gone.
    if (MONGO_unlikely(failEndOfTransactionBackfillRebuildEmptyResult.shouldFail())) {
        result.resetToEmpty();
        appendCursorResponseObject(0LL, request.getNamespace(), BSONArray(), boost::none, &result);
    }

    return parseChangeStreamRebuildResponse(request.getNamespace(), result.obj());
}

StatusWith<CursorResponse> ClusterAggregate::parseChangeStreamRebuildResponse(
    const NamespaceString& nss, const BSONObj& aggregateResult) {
    // When the rebuilt namespace or shard is gone, the nested aggregate returns an empty,
    // already-closed cursor with no command status; surface it as an empty cursor.
    if (!aggregateResult.hasField("ok")) {
        return CursorResponse(nss, CursorId(0), std::vector<BSONObj>{});
    }
    return CursorResponse::parseFromBSON(aggregateResult, nullptr, nss.tenantId());
}

}  // namespace mongo
