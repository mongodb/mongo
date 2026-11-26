// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/s/query/planner/cluster_find.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/timestamp.h"
#include "mongo/client/connection_string.h"
#include "mongo/client/read_preference.h"
#include "mongo/db/api_parameters.h"
#include "mongo/db/auth/action_type.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/auth/resource_pattern.h"
#include "mongo/db/auth/user_name.h"
#include "mongo/db/basic_types.h"
#include "mongo/db/change_stream_metrics_util.h"
#include "mongo/db/client.h"
#include "mongo/db/commands.h"
#include "mongo/db/curop.h"
#include "mongo/db/curop_failpoint_helpers.h"
#include "mongo/db/cursor_in_use_info.h"
#include "mongo/db/end_of_transaction_parameter.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/generic_argument_util.h"
#include "mongo/db/global_catalog/chunk_manager.h"
#include "mongo/db/incremental_feature_rollout.h"
#include "mongo/db/logical_time.h"
#include "mongo/db/matcher/expression.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/pipeline/change_stream_end_of_transaction_backfill_required_info.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/change_stream_invalidation_info.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/pipeline/expression_context_diagnostic_printer.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/canonical_query_encoder.h"
#include "mongo/db/query/compiler/logical_model/sort_pattern/sort_pattern.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/find_common.h"
#include "mongo/db/query/getmore_command_gen.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_knob_descriptors_execution.h"
#include "mongo/db/query/query_planner_common.h"
#include "mongo/db/query/query_request_helper.h"
#include "mongo/db/query/query_settings/query_settings_service.h"
#include "mongo/db/query/query_shape/find_cmd_shape.h"
#include "mongo/db/query/query_shape/query_shape.h"
#include "mongo/db/query/query_shape/query_shape_hash.h"
#include "mongo/db/query/query_stats/find_key.h"
#include "mongo/db/query/query_stats/query_stats.h"
#include "mongo/db/query/shard_key_diagnostic_printer.h"
#include "mongo/db/query/util/cluster_find_util.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/router_role/cluster_commands_helpers.h"
#include "mongo/db/router_role/collection_uuid_mismatch.h"
#include "mongo/db/router_role/router_role.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/service_context.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/db/shard_role/shard_catalog/collection_uuid_mismatch_info.h"
#include "mongo/db/shard_role/shard_catalog/raw_data_operation.h"
#include "mongo/db/sharding_environment/client/num_hosts_targeted_metrics.h"
#include "mongo/db/sharding_environment/client/shard.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/topology/shard_registry.h"
#include "mongo/db/versioning_protocol/database_version.h"
#include "mongo/db/versioning_protocol/shard_version.h"
#include "mongo/db/versioning_protocol/stale_exception.h"
#include "mongo/executor/task_executor_pool.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/compiler.h"
#include "mongo/platform/overflow_arithmetic.h"
#include "mongo/s/analyze_shard_key_common_gen.h"
#include "mongo/s/query/exec/async_results_merger.h"
#include "mongo/s/query/exec/async_results_merger_params_gen.h"
#include "mongo/s/query/exec/cluster_client_cursor.h"
#include "mongo/s/query/exec/cluster_client_cursor_guard.h"
#include "mongo/s/query/exec/cluster_client_cursor_impl.h"
#include "mongo/s/query/exec/cluster_client_cursor_params.h"
#include "mongo/s/query/exec/cluster_cursor_manager.h"
#include "mongo/s/query/exec/cluster_query_result.h"
#include "mongo/s/query/exec/collect_query_stats_mongos.h"
#include "mongo/s/query/exec/establish_cursors.h"
#include "mongo/s/query/planner/cluster_aggregate.h"
#include "mongo/s/query/shard_targeting_helpers.h"
#include "mongo/s/query_analysis_sampler_util.h"
#include "mongo/s/transaction_router.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/decorable.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/intrusive_counter.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {
namespace {
// Ticks for server-side Javascript deprecation log messages.
Rarely _samplerFunctionJs, _samplerWhereClause;

static const BSONObj kSortKeyMetaProjection = BSON("$meta" << "sortKey");
static const BSONObj kGeoNearDistanceMetaProjection = BSON("$meta" << "geoNearDistance");

const char kFindCmdName[] = "find";

// Forces a getMore's end-of-transaction backfill rebuild to fail. An optional 'errorCode' field
// overrides the default error; an optional 'phase' field ("beforeRebuild", the default, or
// "afterRegister") selects whether the failure is injected before the nested rebuild runs or after
// it registered the replacement cursor but before that cursor is pinned.
MONGO_FAIL_POINT_DEFINE(failEndOfTransactionBackfillRebuild);

// Pauses a getMore after the rebuild registered the replacement cursor but before pinning it, so
// another operation can touch the replacement mid-rebuild.
MONGO_FAIL_POINT_DEFINE(hangAfterEndOfTransactionBackfillRebuildRegister);

BSONObj makeFindCommandForShards(OperationContext* opCtx,
                                 const std::set<ShardId>& shardIds,
                                 const CanonicalQuery& query,
                                 IncludeMetrics remoteMetricsToInclude,
                                 const UUID& opKey) {
    auto findCommand = [&]() -> FindCommandRequest {
        if (shardIds.size() > 1) {
            return *uassertStatusOK(ClusterFind::transformQueryForShards(query));
        } else {
            // Forwards the FindCommandRequest as is to a single shard so that limit and skip can
            // be applied on mongod.
            return query.getFindCommandRequest();
        }
    }();

    // Reset the input request's generic arguments and only set the ones needed for the query.
    // TODO: SERVER-90827 Only reset arguments not suitable for passing through to shards.
    GenericArguments args{};
    std::swap(findCommand.getGenericArguments(), args);
    findCommand.setUnwrappedReadPref(std::move(args.getUnwrappedReadPref()));
    findCommand.setMaxTimeMS(args.getMaxTimeMS());
    findCommand.setReadConcern(std::move(args.getReadConcern()));

    query.getExpCtx()->initializeReferencedSystemVariables();

    // Replace the 'letParams' expressions with their values.
    if (auto letParams = findCommand.getLet()) {
        const auto& vars = query.getExpCtx()->variables;
        const auto& vps = query.getExpCtx()->variablesParseState;
        findCommand.setLet(vars.toBSON(vps, *letParams));
    }

    // ExpressionContext may contain previously looked up query settings. Propagate them, and the
    // 'maxTimeMS' resolved from them, to the shards.
    query_settings::applyToShardRequest(
        findCommand, query.getExpCtx()->getQuerySettings(), static_cast<bool>(query.getExplain()));

    // Pass the queryShapeHash to the shards. We must validate that all participating shards can
    // understand 'originalQueryShapeHash' and therefore check the feature flag. We use the last LTS
    // when the FCV is uninitialized, even though find commands cannot execute during initial sync.
    // This is because the feature is exclusively for observability enhancements and should only be
    // applied when we are confident that the shard can correctly read this field, ensuring the
    // query will not error.
    if (feature_flags::gFeatureFlagOriginalQueryShapeHash.isEnabledUseLastLTSFCVWhenUninitialized(
            VersionContext::getDecoration(opCtx),
            serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
        if (auto&& queryShapeHash = CurOp::get(opCtx)->debug().getQueryShapeHash()) {
            findCommand.setOriginalQueryShapeHash(queryShapeHash);
        }
    }

    // Request metrics if necessary.
    {
        // Request query stats metrics if our configuration (e.g., feature flag, sample rate)
        // dictates we should gather metrics, or the user sent the flag to us.
        const auto& origFindReq = query.getFindCommandRequest();
        const bool origIncludeQueryStats =
            origFindReq.getIncludeQueryStatsMetrics().value_or(false);
        if (origIncludeQueryStats || remoteMetricsToInclude.getQueryStats()) {
            findCommand.setIncludeQueryStatsMetrics(true);
        }
    }

    // Only set lsid and txnNumber here. Other transaction-related arguments such as
    // startTransaction will be appended later as needed by the transaction machinery. We don't
    // necessarily want to forward all transaction arguments directly from the input request since
    // we may have already started a transaction for internal purposes (e.g. FLE does this).
    if (auto& lsid = opCtx->getLogicalSessionId()) {
        findCommand.setLsid(generic_argument_util::toLogicalSessionFromClient(*lsid));
    }
    findCommand.setTxnNumber(opCtx->getTxnNumber());
    findCommand.setClientOperationKey(opKey);

    return isRawDataOperation(opCtx) && findCommand.getNamespaceOrUUID().isNamespaceString() &&
            findCommand.getNamespaceOrUUID().nss().isTimeseriesBucketsCollection()
        ? rewriteCommandForRawDataOperation<FindCommandRequest>(
              findCommand.toBSON(), findCommand.getNamespaceOrUUID().nss().coll())
        : findCommand.toBSON();
}

void updateNumHostsTargetedMetrics(OperationContext* opCtx,
                                   const CollectionRoutingInfo& cri,
                                   int nTargetedShards) {
    // Note: It is fine to use 'getAproxNShardsOwningChunks' here because the result is only used to
    // update stats.
    int nShardsOwningChunks =
        cri.hasRoutingTable() ? cri.getChunkManager().getAproxNShardsOwningChunks() : 0;
    auto targetType = NumHostsTargetedMetrics::get(opCtx).parseTargetType(
        opCtx, nTargetedShards, nShardsOwningChunks, cri.isSharded());
    NumHostsTargetedMetrics::get(opCtx).addNumHostsTargeted(
        NumHostsTargetedMetrics::QueryType::kFindCmd, targetType);
}

CursorId runQueryWithoutRetrying(OperationContext* opCtx,
                                 RoutingContext& routingCtx,
                                 const CanonicalQuery& query,
                                 const ReadPreferenceSetting& readPref,
                                 std::vector<BSONObj>* results,
                                 bool* partialResultsReturned,
                                 const NamespaceString& origNss) {
    const auto& findCommand = query.getFindCommandRequest();
    const auto& nss = query.nss();
    const auto& cri = routingCtx.getCollectionRoutingInfo(nss);
    // Get the set of shards on which we will run the query.
    auto shardIds = getTargetedShardsForCanonicalQuery(query, cri);

    IncludeMetrics remoteMetricsToInclude;
    remoteMetricsToInclude.setQueryStats(
        query_stats::shouldRequestRemoteMetrics(CurOp::get(opCtx)->debug()));

    // Construct the query and parameters. Defer setting skip and limit here until
    // we determine if the query is targeting multi-shards or a single shard below.
    ClusterClientCursorParams params(
        nss, APIParameters::get(opCtx), readPref, repl::ReadConcernArgs::get(opCtx), [&] {
            if (!opCtx->getLogicalSessionId())
                return OperationSessionInfoFromClient();

            OperationSessionInfoFromClient osi{*opCtx->getLogicalSessionId(),
                                               opCtx->getTxnNumber()};
            if (TransactionRouter::get(opCtx)) {
                osi.setAutocommit(false);
            }
            return osi;
        }());
    params.originatingCommandObj = CurOp::get(opCtx)->opDescription().getOwned();
    params.batchSize = findCommand.getBatchSize();
    params.tailableMode = query_request_helper::getTailableMode(findCommand);
    params.isAllowPartialResults = findCommand.getAllowPartialResults();
    params.originatingPrivileges = {
        Privilege(ResourcePattern::forExactNamespace(origNss), ActionType::find)};
    params.remoteMetricsToInclude = remoteMetricsToInclude;

    // This is the batchSize passed to each subsequent getMore command issued by the cursor. We
    // usually use the batchSize associated with the initial find, but as it is illegal to send a
    // getMore with a batchSize of 0, we set it to use the default batchSize logic.
    if (params.batchSize && *params.batchSize == 0) {
        params.batchSize = boost::none;
    }

    // $natural sort is actually a hint to use a collection scan, and shouldn't be treated like a
    // sort on mongos. Including a $natural anywhere in the sort spec results in the whole sort
    // being considered a hint to use a collection scan.
    BSONObj sortComparatorObj;
    if (query.getSortPattern() && !findCommand.getSort()[query_request_helper::kNaturalSortField]) {
        // We have already validated the input sort object. Serialize the raw sort spec into one
        // suitable for use as the ordering specification in BSONObj::woCompare(). In particular, we
        // want to eliminate sorts using expressions (like $meta) and replace them with a
        // placeholder. When mongos performs a merge-sort, any $meta expressions have already been
        // performed on the shards. Mongos just needs to know the length of the sort pattern and
        // whether each part of the sort pattern is ascending or descending.
        sortComparatorObj = query.getSortPattern()
                                ->serialize(SortPattern::SortKeySerialization::kForSortKeyMerging)
                                .toBson();
    }

    bool compareWholeSortKeyOnRouter = false;
    if (!query.getSortPattern() &&
        QueryPlannerCommon::hasNode(query.getPrimaryMatchExpression(), MatchExpression::GEO_NEAR)) {
        // There is no specified sort, and there is a GEO_NEAR node. This means we should merge sort
        // by the geoNearDistance. Indicate to the AsyncResultsMerger that it should extract the
        // sort key
        // {"$sortKey": <geoNearDistance>} and sort by the order {"$sortKey": 1}.
        sortComparatorObj = AsyncResultsMerger::kWholeSortKeySortPattern;
        compareWholeSortKeyOnRouter = true;
    }

    // Tailable cursors can't have a sort, which should have already been validated.
    tassert(4457013,
            "tailable cursor unexpectedly has a sort",
            sortComparatorObj.isEmpty() || !findCommand.getTailable());

    try {
        // Establish the cursors with a consistent shardVersion across shards.

        // If we have maxTimeMS and allowPartialResults, then leave some spare time in the opCtx
        // deadline so that we have time to return partial results before the opCtx is killed.
        auto deadline = opCtx->getDeadline();
        if (findCommand.getAllowPartialResults() && findCommand.getMaxTimeMS()) {
            // Reserve 25% of the time budget (up to 100,000 microseconds max) for processing
            // buffered partial results.
            deadline -=
                Microseconds{std::min(1000LL * findCommand.getMaxTimeMS().get() / 4, 100'000LL)};
            LOGV2_DEBUG(
                5746901,
                0,
                "Setting an earlier artificial deadline because the find allows partial results.",
                "deadline"_attr = deadline);
        }

        // Construct the requests that we will use to establish cursors on the targeted
        // shards, attaching the shardVersion and session info, if necessary. Attach our own
        // OperationKey as well so establishCursors won't copy each request.
        std::vector<OperationKey> opKeys{UUID::gen()};
        const auto findCommandToForward = makeFindCommandForShards(
            opCtx, shardIds, query, remoteMetricsToInclude, opKeys.front());
        auto requests = buildVersionedRequests(
            opCtx, query.nss(), cri, shardIds, findCommandToForward, /*eligibleForSampling=*/true);

        // The call to establishCursors has its own timeout mechanism that is controlled by the
        // opCtx, so we don't expect runWithDeadline to throw a timeout at this level. We use
        // runWithDeadline because it has the side effect of pushing a temporary (artificial)
        // deadline onto the opCtx used by establishCursors.
        opCtx->runWithDeadline(deadline, ErrorCodes::MaxTimeMSExpired, [&]() -> void {
            params.remotes =
                establishCursors(opCtx,
                                 Grid::get(opCtx)->getExecutorPool()->getArbitraryExecutor(),
                                 nss,
                                 readPref,
                                 std::move(requests),
                                 findCommand.getAllowPartialResults(),
                                 &routingCtx,
                                 Shard::RetryPolicy::kIdempotent,
                                 std::move(opKeys));
        });
    } catch (const DBException& ex) {
        if (ex.code() == ErrorCodes::CollectionUUIDMismatch) {
            uassertStatusOK(populateCollectionUUIDMismatch(opCtx, ex.toStatus()));
            MONGO_UNREACHABLE_TASSERT(11052364);
        }
        throw;
    }

    // Determine whether the cursor we may eventually register will be single- or multi-target.
    const auto cursorType = params.remotes.size() > 1
        ? ClusterCursorManager::CursorType::MultiTarget
        : ClusterCursorManager::CursorType::SingleTarget;

    // Only set skip, limit and sort to be applied to on the router for the multi-shard case. For
    // the single-shard case skip/limit as well as sorts are applied on mongod.
    if (cursorType == ClusterCursorManager::CursorType::MultiTarget) {
        params.skipToApplyOnRouter = findCommand.getSkip();
        params.limit = findCommand.getLimit();
        params.sortToApplyOnRouter = sortComparatorObj;
        params.compareWholeSortKeyOnRouter = compareWholeSortKeyOnRouter;
    }

    // Transfer the established cursors to a ClusterClientCursor.
    auto ccc = ClusterClientCursorImpl::make(
        opCtx, Grid::get(opCtx)->getExecutorPool()->getArbitraryExecutor(), std::move(params));

    // Retrieve enough data from the ClusterClientCursor for the first batch of results.

    FindCommon::waitInFindBeforeMakingBatch(opCtx, query, &routerWaitInFindBeforeMakingBatch);

    if (findCommand.getAllowPartialResults() &&
        opCtx->checkForInterruptNoAssert().code() == ErrorCodes::MaxTimeMSExpired) {
        // MaxTimeMS is expired in the router, but some remotes may still have outstanding requests.
        // Wait for all remotes to expire their requests.

        // Maximum number of 1ms sleeps to wait for remote cursors to be exhausted.
        constexpr int kMaxAttempts = 10;
        for (int remainingAttempts = kMaxAttempts; !ccc->remotesExhausted(); remainingAttempts--) {
            if (!remainingAttempts) {
                LOGV2_DEBUG(
                    5746900,
                    0,
                    "MaxTimeMSExpired error was seen on the router, but partial results cannot be "
                    "returned because the remotes did not give the expected MaxTimeMS error within "
                    "kMaxAttempts.");
                // Reveal the MaxTimeMSExpired error.
                opCtx->checkForInterrupt();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    auto cursorState = ClusterCursorManager::CursorState::NotExhausted;
    FindCommon::BSONArrayResponseSizeTracker responseSizeTracker;

    // This loop will load enough results from the shards for a full first batch.  At first, these
    // results come from the initial batches that were obtained when establishing cursors, but
    // ClusterClientCursor::next will fetch further results if necessary.
    while (!FindCommon::enoughForFirstBatch(findCommand, results->size())) {
        auto next = uassertStatusOK(ccc->next());
        if (findCommand.getAllowPartialResults() && ccc->remotesExhausted()) {
            cursorState = ClusterCursorManager::CursorState::Exhausted;
        }
        if (next.isEOF()) {
            // We reached end-of-stream. If the cursor is not tailable, then we mark it as
            // exhausted. If it is tailable, usually we keep it open (i.e. "NotExhausted") even
            // when we reach end-of-stream. However, if all the remote cursors are exhausted, there
            // is no hope of returning data and thus we need to close the mongos cursor as well.
            if (!ccc->isTailable() || ccc->remotesExhausted()) {
                cursorState = ClusterCursorManager::CursorState::Exhausted;
            }
            break;
        }

        auto nextObj = *next.getResult();

        // If adding this object will cause us to exceed the message size limit, then we stash it
        // for later.
        if (!responseSizeTracker.haveSpaceForNext(nextObj)) {
            ccc->queueResult(nextObj);
            break;
        }

        // Add doc to the batch.
        responseSizeTracker.add(nextObj);
        results->push_back(std::move(nextObj));
    }

    ccc->detachFromOperationContext();

    if (findCommand.getSingleBatch() && !ccc->isTailable()) {
        cursorState = ClusterCursorManager::CursorState::Exhausted;
    }

    // Check if the cursor is at EOF after filling the batch. This avoids registering a cursor
    // that would immediately return no results on the next getMore.
    if (cursorState == ClusterCursorManager::CursorState::NotExhausted && !ccc->isTailable() &&
        ccc->isEOF()) {
        cursorState = ClusterCursorManager::CursorState::Exhausted;
    }

    auto&& opDebug = CurOp::get(opCtx)->debug();
    // Fill out query exec properties.
    opDebug.nShards = ccc->getNumRemotes();
    opDebug.getAdditiveMetrics().nBatches = 1;

    // If the caller wants to know whether the cursor returned partial results, set it here.
    if (partialResultsReturned) {
        // Missing results can come either from the first batches or from the ccc's later batches.
        *partialResultsReturned = ccc->partialResultsReturned();
    }

    CurOp::get(opCtx)->setEndOfOpMetrics(results->size());
    // If the cursor is exhausted, then there are no more results to return and we don't need to
    // allocate a cursor id.
    if (cursorState == ClusterCursorManager::CursorState::Exhausted) {
        opDebug.cursorExhausted = true;

        if (shardIds.size() > 0) {
            updateNumHostsTargetedMetrics(opCtx, cri, shardIds.size());
        }
        if (const auto remoteMetrics = ccc->takeRemoteMetrics()) {
            opDebug.getAdditiveMetrics().aggregateDataBearingNodeMetrics(*remoteMetrics);
        }
        collectQueryStatsMongos(opCtx, ccc->takeKey());
        return CursorId(0);
    }

    // Register the cursor with the cursor manager for subsequent getMore's.

    auto cursorManager = Grid::get(opCtx)->getCursorManager();
    const auto cursorLifetime = findCommand.getNoCursorTimeout()
        ? ClusterCursorManager::CursorLifetime::Immortal
        : ClusterCursorManager::CursorLifetime::Mortal;
    auto authUser = AuthorizationSession::get(opCtx->getClient())->getAuthenticatedUserName();
    collectQueryStatsMongos(opCtx, ccc);

    auto cursorId = uassertStatusOK(cursorManager->registerCursor(
        opCtx, ccc.releaseCursor(), origNss, cursorType, cursorLifetime, authUser));

    // Record the cursorID in CurOp.
    opDebug.cursorid = cursorId;

    if (shardIds.size() > 0) {
        updateNumHostsTargetedMetrics(opCtx, cri, shardIds.size());
    }

    return cursorId;
}

/**
 * Populates or re-populates some state of the OperationContext from what's stored on the cursor
 * and/or what's specified on the request.
 */
Status setUpOperationContextStateForGetMore(OperationContext* opCtx,
                                            const GetMoreCommandRequest& cmd,
                                            const ClusterCursorManager::PinnedCursor& cursor) {
    if (auto readPref = cursor->getReadPreference()) {
        ReadPreferenceSetting::get(opCtx) = *readPref;
    }

    if (auto readConcern = cursor->getReadConcern()) {
        // Used to return "atClusterTime" in cursor replies to clients for snapshot reads.
        repl::ReadConcernArgs::get(opCtx) = *readConcern;
    }

    // Restore rawData onto the opCtx.
    isRawDataOperation(opCtx) = cursor->getRawData();

    // Restore the IFR context that this cursor's plan was built under. The feature-flag values
    // stamped onto outbound shard requests come from this opCtx decoration (see
    // ClientMetadataPropagationEgressHook::writeRequestMetadata), not from the pipeline's
    // ExpressionContext. The GetMore should retain IFR flag values as dictated by the router's
    // outbound request.
    IncrementalFeatureRolloutContext::set(opCtx, cursor->cloneIfrContext());

    auto apiParamsFromClient = APIParameters::get(opCtx);
    uassert(
        ErrorCodes::APIMismatchError,
        fmt::format("API parameter mismatch: getMore used params {}, the cursor-creating command "
                    "used {}",
                    apiParamsFromClient.toBSON().toString(),
                    cursor->getAPIParameters().toBSON().toString()),
        apiParamsFromClient == cursor->getAPIParameters());

    // If the originating command had a 'comment' field, we extract it and set it on opCtx. Note
    // that if the 'getMore' command itself has a 'comment' field, we give precedence to it.
    auto comment = cursor->getOriginatingCommand()["comment"];
    if (!opCtx->getComment() && comment) {
        std::lock_guard<Client> lk(*opCtx->getClient());
        opCtx->setComment(comment.wrap());
    }

    if (cursor->isTailableAndAwaitData()) {
        // For tailable + awaitData cursors, the request may have indicated a maximum amount of time
        // to wait for new data. If not, default it to 1 second.  We track the deadline instead via
        // the 'waitForInsertsDeadline' decoration.
        auto timeout = Milliseconds{cmd.getMaxTimeMS().value_or(1000)};
        awaitDataState(opCtx).waitForInsertsDeadline =
            opCtx->getServiceContext()->getPreciseClockSource()->now() + timeout;
        awaitDataState(opCtx).shouldWaitForInserts = true;
        tassert(11052356,
                "Cursor type does not support maxTimeMS on getMore",
                cursor->setAwaitDataTimeout(timeout).isOK());
    } else if (cmd.getMaxTimeMS()) {
        return {ErrorCodes::BadValue,
                "maxTimeMS can only be used with getMore for tailable, awaitData cursors"};
    } else if (cursor->getLeftoverMaxTimeMicros() < Microseconds::max()) {
        // Be sure to do this only for non-tailable cursors.
        opCtx->setDeadlineAfterNowBy(cursor->getLeftoverMaxTimeMicros(),
                                     ErrorCodes::MaxTimeMSExpired);
    }
    return Status::OK();
}


void earlyExitWithNoResults(OperationContext* opCtx,
                            std::unique_ptr<FindCommandRequest> origRequest,
                            rpc::ReplyBuilderInterface* const result,
                            const MatchExpressionParser::AllowedFeatureSet& allowedFeatures,
                            bool didDoFLERewrite) {
    const auto& origNss = origRequest->getNamespaceOrUUID().nss();
    uassert(CollectionUUIDMismatchInfo(origNss.dbName(),
                                       *origRequest->getCollectionUUID(),
                                       std::string{origNss.coll()},
                                       boost::none),
            "Database does not exist",
            !origRequest->getCollectionUUID());

    // Register the query into the query stats.
    const auto query = ClusterFind::generateAndValidateCanonicalQuery(
        opCtx,
        origNss,
        std::move(origRequest),
        boost::none,
        allowedFeatures,
        /*mustRegisterRequestToQueryStats=*/!didDoFLERewrite);
    collectQueryStatsMongos(opCtx, std::move(CurOp::get(opCtx)->debug().getQueryStatsInfo().key));

    auto cursorId = CursorId(0);

    CursorResponseBuilder::Options options;
    options.isInitialResponse = true;
    if (!opCtx->inMultiDocumentTransaction()) {
        options.atClusterTime = repl::ReadConcernArgs::get(opCtx).getArgsAtClusterTime();
    }
    CursorResponseBuilder firstBatch(result, options);
    firstBatch.setPartialResultsReturned(false);
    firstBatch.done(cursorId, origNss);
}

StatusWith<ClusterCursorManager::PinnedCursor> checkOutCursorWithRetries(
    OperationContext* opCtx,
    CursorId cursorId,
    AuthorizationSession* authzSession,
    std::string_view commandName) {
    auto cursorManager = Grid::get(opCtx)->getCursorManager();
    AuthzCheckFn authChecker = [&authzSession](AuthzCheckFnInputType userName) -> Status {
        return authzSession->isCoauthorizedWith(userName)
            ? Status::OK()
            : Status(ErrorCodes::Unauthorized, "User not authorized to access cursor");
    };

    Backoff retryBackoff{Seconds(1), Milliseconds::max()};

    const size_t maxAttempts = internalQueryGetMoreMaxCursorPinRetryAttempts.loadRelaxed();
    for (size_t attempt = 1; attempt <= maxAttempts; ++attempt) {
        auto statusWithCursorPin =
            cursorManager->checkOutCursor(cursorId,
                                          opCtx,
                                          authChecker,
                                          ClusterCursorManager::AuthCheck::kCheckSession,
                                          commandName);
        auto status = statusWithCursorPin.getStatus();
        if (status.isOK()) {
            return statusWithCursorPin;
        }
        // We only return CursorInUse errors if the command that is holding the cursor is
        // "releaseMemory".
        if (attempt == maxAttempts || status.code() != ErrorCodes::CursorInUse) {
            return statusWithCursorPin;
        }
        auto extraInfo = status.extraInfo<CursorInUseInfo>();
        if (extraInfo == nullptr || extraInfo->commandName() != "releaseMemory") {
            return statusWithCursorPin;
        }
        Milliseconds sleepDuration = retryBackoff.nextSleep();
        LOGV2_DEBUG(10546601,
                    3,
                    "getMore failed to pin cursor, because it is held by releaseMemory "
                    "command. Will retry after sleep.",
                    "sleepDuration"_attr = sleepDuration,
                    "attempt"_attr = attempt);
        opCtx->sleepFor(sleepDuration);
    }
    MONGO_UNREACHABLE_TASSERT(10546600);
}

/**
 * IFR kill switch for change stream v2 precise shard targeting. If this cursor was opened on the v2
 * path but an operator has since disabled the IFR flag, retire it with a resumable error so the
 * stream reopens on the v1 path. This is a no-op for v1 and non-change-stream cursors.
 */
void ensureChangeStreamShardTargetingStillEnabled(
    ClusterCursorManager::PinnedCursor& pinnedCursor) {
    // NOTE: we deliberately read the live flag value via checkEnabled() here, NOT the saved value
    // from the operation's IFR context. The IFR context records the value seen when the cursor was
    // opened, which for a v2 cursor is always 'true', reading it would defeat the kill switch.
    if (pinnedCursor->usesChangeStreamV2ShardTargeting() &&
        !feature_flags::gFeatureFlagChangeStreamReaderV2.checkEnabled()) {
        // Throw a resumable error and leave 'pinnedCursor' unreturned, so its destructor kills the
        // cursor instead of returning it to the manager as still-open.
        uasserted(ErrorCodes::RetryChangeStream,
                  "Change stream v2 shard targeting was disabled; resuming on the v1 path");
    }
}

/**
 * Kill switch for the end-of-transaction change stream feature. If this cursor was opened with
 * 'showEndOfTransaction: required' but an operator has since disabled the feature (the
 * 'featureFlagEndOfTransactionChangeEventSynthesis' feature flag or the 'allowEndOfTransaction'
 * server parameter), fail it with a non-resumable error so the consumer learns that the stream can
 * no longer emit endOfTransaction events. This is a no-op for other cursors.
 */
void ensureChangeStreamEndOfTransactionStillEnabled(
    ClusterCursorManager::PinnedCursor& pinnedCursor) {
    if (!pinnedCursor->requiresEndOfTransaction()) {
        return;
    }

    // Read the current feature flag and server parameter values, not the snapshot taken when the
    // cursor was opened.
    if (feature_flags::gFeatureFlagEndOfTransactionChangeEventSynthesis.isEnabled() &&
        isAllowEndOfTransactionEnabled()) {
        return;
    }

    // Throw and leave 'pinnedCursor' unreturned, so its destructor kills the cursor instead of
    // returning it to the manager as still-open.
    uasserted(ErrorCodes::ChangeStreamFatalError,
              "This change stream was opened with 'showEndOfTransaction: required', but the "
              "end-of-transaction feature has since been disabled (the "
              "'featureFlagEndOfTransactionChangeEventSynthesis' feature flag or the "
              "'allowEndOfTransaction' server parameter was turned off), so it can no longer emit "
              "endOfTransaction events");
}

/**
 * The outcome of a getMore's transparent end-of-transaction change stream rebuild.
 */
struct EndOfTransactionBackfillRebuildOutcome {
    // Whether the rebuilt stream registered a replacement cursor; false means it closed without
    // a cursor and the logical stream is exhausted.
    bool registeredReplacementCursor = true;

    // The post-batch resume token to report, meaningful only when 'registeredReplacementCursor'
    // is false and the rebuilt stream carried no token of its own.
    BSONObj postBatchResumeToken;
};

/**
 * Throws when the 'failEndOfTransactionBackfillRebuild' fail point is configured for 'phase'. An
 * absent 'phase' field means "beforeRebuild"; the optional 'errorCode' field overrides the default
 * error. Call only while the fail point is active.
 */
void failEndOfTransactionBackfillRebuildAtPhase(const BSONObj& data, std::string_view phase) {
    const std::string configuredPhase =
        data.hasField("phase") ? data["phase"].String() : "beforeRebuild";
    if (configuredPhase != phase) {
        return;
    }
    auto errorCode =
        data["errorCode"] ? data["errorCode"].safeNumberLong() : ErrorCodes::ChangeStreamFatalError;
    uasserted(errorCode, "Hit the 'failEndOfTransactionBackfillRebuild' fail point");
}

/**
 * Rebuilds the change stream behind 'pinnedCursor' in place to satisfy an end-of-transaction
 * lookback kickback, preserving the cursor id. On success the replacement cursor is moved into
 * 'pinnedCursor'. If the rebuilt stream closed without a cursor, 'batch' is cleared and the
 * outcome carries the resume token. Throws after removing the rebuild placeholder on failure.
 */
EndOfTransactionBackfillRebuildOutcome performEndOfTransactionBackfillRebuild(
    OperationContext* opCtx,
    const GetMoreCommandRequest& cmd,
    AuthorizationSession* authzSession,
    CursorId cursorId,
    Timestamp backfillFloor,
    const BSONObj& resumeToken,
    StatusWith<ClusterCursorManager::PinnedCursor>& pinnedCursor,
    std::vector<BSONObj>& batch) {
    // Tracks the current cursor: the old one now, the replacement once the rebuild pins it.
    auto& cursor = pinnedCursor.getValue();

    // Capture what the rebuild needs before the old cursor is deregistered. Use the unredacted
    // command, since the diagnostic copy may have had its pipeline stripped and cannot be re-run.
    const BSONObj originatingCommand = cursor->getOriginatingCommandForEndOfTransactionRebuild();
    const PrivilegeVector privileges = cursor->getOriginatingPrivileges();
    const int rebuildsSoFar = cursor->getEndOfTransactionRebuildCount();

    // Bound kickback-driven rebuilds over the stream's lifetime; once exhausted, fail rather
    // than loop.
    const int maxRebuilds =
        QueryKnobConfiguration::get(opCtx).getChangeStreamEndOfTransactionMaxRebuilds();
    uassert(ErrorCodes::ChangeStreamFatalError,
            str::stream() << "The change stream exceeded the maximum number of end-of-transaction "
                             "backfill rebuilds ('changeStreamEndOfTransactionMaxRebuilds' = "
                          << maxRebuilds << ")",
            rebuildsSoFar < maxRebuilds);

    // The batch is discarded and re-fetched below, so drop its delivered-document accounting
    // first to avoid double counting.
    cursor->discardInProgressBatchMetrics();

    // Move the old cursor's metrics onto the replacement so the rebuild does not reset the
    // stream's accounting to zero.
    auto lifetimeMetrics = cursor->takeLifetimeMetrics();

    // Keep the cursor id registered across the rebuild: detaching leaves a placeholder marked
    // in-use by this getMore, so a concurrent killCursors or getMore sees it as in-use rather
    // than CursorNotFound, and a kill arriving during the rebuild is not lost.
    cursor.detachCursorKeepingEntry();

    // Set once the replacement cursor is pinned and the moved accounting folded into it; it then
    // records the stream's accounting on close, so the failure path must not. If it is never
    // adopted, the failure path records the accounting instead.
    bool replacementAdopted = false;

    EndOfTransactionBackfillRebuildOutcome outcome;

    // If the rebuild leaves no adopted replacement, record the metrics moved off the old cursor
    // so the stream's lifespan and read counters are not lost.
    try {
        // Force the rebuild to fail before the nested rebuild runs, so the failure-path accounting
        // can be tested.
        failEndOfTransactionBackfillRebuild.execute([](const BSONObj& data) {
            failEndOfTransactionBackfillRebuildAtPhase(data, "beforeRebuild");
        });

        // Seed the nested rebuild's budget with this stream's lifetime count plus this rebuild,
        // so the nested aggregate continues the shared budget.
        change_stream::kEndOfTransactionRebuildState(opCtx).rebuildCount = rebuildsSoFar + 1;

        auto rebuilt = ClusterAggregate::rebuildChangeStreamForBackfill(
            opCtx, originatingCommand, privileges, backfillFloor, resumeToken, cursorId);
        uassertStatusOK(rebuilt.getStatus());

        // If the rebuilt stream closed without a cursor there is nothing to pin: remove the
        // placeholder and close the logical stream, rather than pin an unregistered id and
        // surface a spurious CursorNotFound.
        if (rebuilt.getValue().getCursorId() == 0) {
            ClusterClientCursorImpl::recordOrphanedLifetimeMetrics(opCtx, lifetimeMetrics);
            Grid::get(opCtx)->getCursorManager()->removeDetachedPlaceholder(opCtx, cursorId);

            // An empty, already-closed rebuild carries no post-batch resume token; fall back to
            // the token last handed to the consumer so the stream ends cleanly.
            outcome.postBatchResumeToken =
                rebuilt.getValue().getPostBatchResumeToken().value_or(resumeToken);
            outcome.registeredReplacementCursor = false;

            // The replacement was to re-fetch this batch's events from the consumer's resume
            // position but closed without doing so; returning the batch would hand the consumer
            // events after the reported resume token, causing duplicates. Drop it.
            batch.clear();
            return outcome;
        }

        // The rebuilt cursor is registered under the same id; pin it and continue reading.

        // Pause after the rebuild registered its replacement cursor but before this getMore pins
        // it, so another operation can touch the replacement while the rebuild is in flight.
        if (MONGO_unlikely(hangAfterEndOfTransactionBackfillRebuildRegister.shouldFail())) {
            hangAfterEndOfTransactionBackfillRebuildRegister.pauseWhileSet();
        }

        // Fail after the rebuild succeeded, to exercise the failure path with a live replacement
        // cursor.
        failEndOfTransactionBackfillRebuild.execute([](const BSONObj& data) {
            failEndOfTransactionBackfillRebuildAtPhase(data, "afterRegister");
        });

        pinnedCursor = checkOutCursorWithRetries(
            opCtx, cursorId, authzSession, GetMoreCommandRequest::kCommandParameterFieldName);
        uassertStatusOK(pinnedCursor.getStatus());

        // Fold the moved accounting into the replacement as soon as it is pinned, so the stream
        // records a single lifespan; from here on the failure path must not record it.
        cursor->addLifetimeMetrics(lifetimeMetrics);
        replacementAdopted = true;

        // Honor a killCursors that arrived during the rebuild by killing the rebuilt cursor.
        if (opCtx->isKillPending()) {
            cursor.returnCursor(ClusterCursorManager::CursorState::Exhausted);
            uasserted(ErrorCodes::CursorKilled, "cursor was killed while being rebuilt");
        }
    } catch (...) {
        // Remove the placeholder the failed rebuild left registered. Record the moved accounting
        // only when no replacement adopted it: an adopted one records the lifespan itself, so
        // recording here would add a second, shortened sample.
        Grid::get(opCtx)->getCursorManager()->removeDetachedPlaceholder(opCtx, cursorId);
        if (!replacementAdopted) {
            ClusterClientCursorImpl::recordOrphanedLifetimeMetrics(opCtx, lifetimeMetrics);
        }
        // Unconditionally rethrow the original exception after the cleanup.
        throw;
    }

    // Carry the stream's lifetime rebuild count forward: the nested rebuild seeds the replacement
    // from the decoration and advances it, so read it back rather than assuming exactly one.
    cursor->setEndOfTransactionRebuildCount(
        change_stream::kEndOfTransactionRebuildState(opCtx).rebuildCount);

    // The replacement was pinned by the nested aggregate, bypassing
    // setUpOperationContextStateForGetMore, so its results merger has no await-data timeout.
    // Re-apply the client's timeout so this fetch waits as asked and the outbound shard getMores
    // carry the matching 'maxTimeMS'; the opCtx-level 'waitForInsertsDeadline' still bounds it.
    if (cursor->isTailableAndAwaitData()) {
        tassert(
            13878208,
            "Cursor type does not support maxTimeMS on getMore",
            cursor->setAwaitDataTimeout(Milliseconds{cmd.getMaxTimeMS().value_or(1000)}).isOK());
        // The rebuild discarded the batch, so restore the await-data wait flag that a result in it
        // may have cleared; otherwise the merger returns an empty batch without waiting.
        awaitDataState(opCtx).shouldWaitForInserts = true;
    }

    return outcome;
}

}  // namespace


std::unique_ptr<CanonicalQuery> ClusterFind::generateAndValidateCanonicalQuery(
    OperationContext* opCtx,
    const NamespaceString& origNss,
    std::unique_ptr<FindCommandRequest> cmdRequest,
    boost::optional<ExplainOptions::Verbosity> explain,
    const MatchExpressionParser::AllowedFeatureSet& allowedFeatures,
    bool mustRegisterRequestToQueryStats) {

    auto expCtx =
        ExpressionContextBuilder{}.fromRequest(opCtx, *cmdRequest).explain(explain).build();

    auto parsedFind = uassertStatusOK(parsed_find_command::parse(
        expCtx, {.findCommand = std::move(cmdRequest), .allowedFeatures = allowedFeatures}));

    // Compute QueryShapeHash and record it in CurOp.
    query_shape::DeferredQueryShape deferredShape{[&]() {
        return shape_helpers::tryMakeShape<query_shape::FindCmdShape>(*parsedFind, expCtx);
    }};
    auto queryShapeHash = CurOp::get(opCtx)->debug().ensureQueryShapeHash(
        opCtx, [&]() { return shape_helpers::computeQueryShapeHash(expCtx, deferredShape); });

    // Resolve the query settings for this operation.
    auto& querySettingsService = query_settings::QuerySettingsService::get(opCtx);
    querySettingsService.initializeSettingsForQuery(
        expCtx, queryShapeHash, parsedFind->findCommandRequest->getQuerySettings());

    if (mustRegisterRequestToQueryStats) {
        query_stats::registerRequest(
            expCtx->getOperationContext(), expCtx->getNamespaceString(), [&]() {
                // This callback is either never invoked or invoked immediately within
                // registerRequest, so use-after-move of parsedFind isn't an issue.
                uassertStatusOKWithContext(deferredShape->getStatus(),
                                           "Failed to compute query shape");
                return std::make_unique<query_stats::FindKey>(
                    expCtx, *parsedFind->findCommandRequest, std::move(deferredShape->getValue()));
            });
    }

    auto query = std::make_unique<CanonicalQuery>(
        CanonicalQueryParams{.expCtx = expCtx, .parsedFind = std::move(parsedFind)});

    //
    //  Performing some validations against the canonical query.
    //
    const auto& findCommand = query->getFindCommandRequest();
    const auto& qNss = query->nss();

    // Projection on the reserved sort key field is illegal in mongos.
    if (findCommand.getProjection().hasField(AsyncResultsMerger::kSortKeyField)) {
        uasserted(ErrorCodes::BadValue,
                  str::stream() << "Projection contains illegal field '"
                                << AsyncResultsMerger::kSortKeyField
                                << "': " << findCommand.getProjection());
    }

    // Attempting to establish a resumable query through mongoS is illegal.
    uassert(ErrorCodes::BadValue,
            "Queries on mongoS may not request or provide a resume token",
            !findCommand.getRequestResumeToken() && findCommand.getResumeAfter().isEmpty() &&
                findCommand.getStartAt().isEmpty());

    uassert(ErrorCodes::InvalidNamespace,
            "Cannot specify find without a real namespace",
            !qNss.isCollectionlessAggregateNS());


    if (query->getExpCtx()->getServerSideJsConfig().where && _samplerWhereClause.tick()) {
        LOGV2_WARNING(8996504,
                      "$where is deprecated. For more information, see "
                      "https://www.mongodb.com/docs/manual/reference/operator/query/where/");
    }

    if (query->getExpCtx()->getServerSideJsConfig().function && _samplerFunctionJs.tick()) {
        LOGV2_WARNING(8996505,
                      "$function is deprecated. For more information, see "
                      "https://www.mongodb.com/docs/manual/reference/operator/"
                      "aggregation/function/");
    }

    // Evaluate let params once: not per shard, and not per retry.
    if (auto letParams = findCommand.getLet()) {
        auto* expCtx = query->getExpCtx().get();
        expCtx->variables.seedVariablesWithLetParameters(
            expCtx, *letParams, [](const Expression* expr) {
                return expression::getDependencies(expr).hasNoRequirements();
            });
    }

    return query;
}

void ClusterFind::runQuery(OperationContext* opCtx,
                           std::unique_ptr<FindCommandRequest> originalRequest,
                           const NamespaceString& origNss,
                           const ReadPreferenceSetting& readPref,
                           const MatchExpressionParser::AllowedFeatureSet& allowedFeatures,
                           rpc::ReplyBuilderInterface* const result,
                           bool didDoFLERewrite) {
    sharding::router::CollectionRouter router(opCtx, origNss);
    try {
        router.routeWithRoutingContext(
            FindCommandRequest::kCommandName,
            [&](OperationContext* opCtx, RoutingContext& originalRoutingCtx) {
                // Clear the bodyBuilder since this lambda function may be retried if the router
                // cache is stale.
                result->getBodyBuilder().resetToEmpty();

                // Transform the nss, routingCtx and cmdObj if the 'rawData' field is enabled and
                // the collection is timeseries.
                const auto targeter = CollectionRoutingInfoTargeter(opCtx, origNss);
                auto qNss = origNss;
                auto cmdRequest = std::make_unique<FindCommandRequest>(*originalRequest);
                auto& routingCtx = performTimeseriesTranslationAccordingToRoutingInfo(
                    opCtx,
                    origNss,
                    targeter,
                    originalRoutingCtx,
                    [&](const NamespaceString& translatedNss) {
                        cmdRequest->setNss(translatedNss);
                        qNss = translatedNss;
                    });

                auto query = ClusterFind::generateAndValidateCanonicalQuery(
                    opCtx,
                    origNss,
                    std::move(cmdRequest),
                    boost::none,
                    allowedFeatures,
                    /*mustRegisterRequestToQueryStats=*/!didDoFLERewrite);

                // Create an RAII object that prints useful information about the ExpressionContext
                // in the case of a tassert or crash.
                ScopedDebugInfo expCtxDiagnostics(
                    "ExpCtxDiagnostics",
                    diagnostic_printers::ExpressionContextPrinter{query->getExpCtx()});

                // Mongos doesn't know beforehand which execution engine will be used, so we use
                // the classic encoding method by default.
                auto planCacheShapeHash = canonical_query_encoder::computeHash(
                    canonical_query_encoder::encodeClassic(*query));
                auto* curOp = CurOp::get(opCtx);
                {
                    auto debugInfoLock = curOp->lockCrossThreadDebugInfo();
                    curOp->debug().planCacheShapeHash = planCacheShapeHash;
                }

                // If this is a viewless timeseries namespace, run the equivalent aggregation (which
                // writes its own cursor response into 'result') and short-circuit the normal find
                // path.
                if (result) {
                    if (auto cursorId =
                            cluster_find_util::convertFindAndRunAggregateIfViewlessTimeseries(
                                opCtx,
                                routingCtx,
                                origNss,
                                result,
                                query->getFindCommandRequest(),
                                query->getExpCtx()->getQuerySettings())) {
                        return;
                    }
                }
                const auto& cri = routingCtx.getCollectionRoutingInfo(qNss);

                // Create an RAII object that prints the collection's shard key in the case of a
                // tassert or crash.
                ScopedDebugInfo shardKeyDiagnostics(
                    "ShardKeyDiagnostics",
                    diagnostic_printers::ShardKeyDiagnosticPrinter{
                        cri.isSharded() ? cri.getChunkManager().getShardKeyPattern().toBSON()
                                        : BSONObj()});

                try {
                    std::vector<BSONObj> batch;
                    bool partialResultsReturned = false;

                    // Do the work to generate the first batch of results. This blocks waiting to
                    // get responses from the shard(s).
                    auto cursorId = runQueryWithoutRetrying(opCtx,
                                                            routingCtx,
                                                            *query,
                                                            readPref,
                                                            &batch,
                                                            &partialResultsReturned,
                                                            origNss);
                    CursorResponseBuilder::Options options;
                    options.isInitialResponse = true;
                    if (!opCtx->inMultiDocumentTransaction()) {
                        options.atClusterTime =
                            repl::ReadConcernArgs::get(opCtx).getArgsAtClusterTime();
                    }
                    CursorResponseBuilder firstBatch(result, options);
                    for (const auto& obj : batch) {
                        firstBatch.append(obj);
                    }
                    firstBatch.setPartialResultsReturned(partialResultsReturned);
                    firstBatch.done(cursorId, origNss);
                } catch (
                    const ExceptionFor<ErrorCodes::CommandOnShardedViewNotSupportedOnMongod>& ex) {
                    auto bodyBuilder = result->getBodyBuilder();
                    bodyBuilder.resetToEmpty();

                    auto aggRequestOnView = query_request_conversion::asAggregateCommandRequest(
                        query->getFindCommandRequest(), /*hasExplain=*/false);

                    if (!query_settings::isDefault(query->getExpCtx()->getQuerySettings())) {
                        aggRequestOnView.setQuerySettings(query->getExpCtx()->getQuerySettings());
                    }

                    uassertStatusOK(ClusterAggregate::retryOnViewOrIFRKickbackError(
                        opCtx,
                        aggRequestOnView,
                        *ex.extraInfo<ResolvedNamespace>(),
                        origNss,
                        {Privilege(ResourcePattern::forExactNamespace(origNss), ActionType::find)},
                        boost::none,
                        &bodyBuilder));

                } catch (DBException& ex) {
                    LOGV2_DEBUG(10369901,
                                1,
                                "Received error status for query",
                                "query"_attr = redact(query->toStringShort()),
                                "error"_attr = redact(ex));
                    throw;
                }
            });
    } catch (const ExceptionFor<ErrorCodes::NamespaceNotFound>&) {
        result->getBodyBuilder().resetToEmpty();

        // If the database doesn't exist, we successfully return an empty result set without
        // creating a cursor.
        earlyExitWithNoResults(
            opCtx, std::move(originalRequest), result, allowedFeatures, didDoFLERewrite);
    }
}

/**
 * Validates that the lsid on the OperationContext matches that on the cursor, returning it to the
 * ClusterClusterCursor manager if it does not.
 */
void validateLSID(OperationContext* opCtx,
                  int64_t cursorId,
                  const ClusterCursorManager::PinnedCursor& cursor) {
    if (opCtx->getLogicalSessionId() && !cursor->getLsid()) {
        uasserted(50799,
                  str::stream() << "Cannot run getMore on cursor " << cursorId
                                << ", which was not created in a session, in session "
                                << *opCtx->getLogicalSessionId());
    }

    if (!opCtx->getLogicalSessionId() && cursor->getLsid()) {
        uasserted(50800,
                  str::stream() << "Cannot run getMore on cursor " << cursorId
                                << ", which was created in session " << *cursor->getLsid()
                                << ", without an lsid");
    }

    if (opCtx->getLogicalSessionId() && cursor->getLsid() &&
        (*opCtx->getLogicalSessionId() != *cursor->getLsid())) {
        uasserted(50801,
                  str::stream() << "Cannot run getMore on cursor " << cursorId
                                << ", which was created in session " << *cursor->getLsid()
                                << ", in session " << *opCtx->getLogicalSessionId());
    }
}

/**
 * Validates that the txnNumber on the OperationContext matches that on the cursor, returning it to
 * the ClusterClusterCursor manager if it does not.
 */
void validateTxnNumber(OperationContext* opCtx,
                       int64_t cursorId,
                       const ClusterCursorManager::PinnedCursor& cursor) {
    if (opCtx->getTxnNumber() && !cursor->getTxnNumber()) {
        uasserted(50802,
                  str::stream() << "Cannot run getMore on cursor " << cursorId
                                << ", which was not created in a transaction, in transaction "
                                << *opCtx->getTxnNumber());
    }

    if (!opCtx->getTxnNumber() && cursor->getTxnNumber()) {
        uasserted(50803,
                  str::stream() << "Cannot run getMore on cursor " << cursorId
                                << ", which was created in transaction " << *cursor->getTxnNumber()
                                << ", without a txnNumber");
    }

    if (opCtx->getTxnNumber() && cursor->getTxnNumber() &&
        (*opCtx->getTxnNumber() != *cursor->getTxnNumber())) {
        uasserted(50804,
                  str::stream() << "Cannot run getMore on cursor " << cursorId
                                << ", which was created in transaction " << *cursor->getTxnNumber()
                                << ", in transaction " << *opCtx->getTxnNumber());
    }
}

/**
 * Validates that the OperationSessionInfo (i.e. txnNumber and lsid) on the OperationContext match
 * that stored on the cursor. The cursor is returned to the ClusterCursorManager if it does not.
 */
void validateOperationSessionInfo(OperationContext* opCtx,
                                  int64_t cursorId,
                                  ClusterCursorManager::PinnedCursor* cursor) {
    ScopeGuard returnCursorGuard(
        [cursor] { cursor->returnCursor(ClusterCursorManager::CursorState::NotExhausted); });
    validateLSID(opCtx, cursorId, *cursor);
    validateTxnNumber(opCtx, cursorId, *cursor);
    returnCursorGuard.dismiss();
}

StatusWith<std::unique_ptr<FindCommandRequest>> ClusterFind::transformQueryForShards(
    const CanonicalQuery& query) {
    const FindCommandRequest& findCommand = query.getFindCommandRequest();

    // If there is a limit, we forward the sum of the limit and the skip.
    auto swNewLimit = addLimitAndSkipForShards(findCommand.getLimit(), findCommand.getSkip());
    if (!swNewLimit.isOK()) {
        return swNewLimit.getStatus();
    }

    // If there is a sort other than $natural, we send a sortKey meta-projection to the remote node.
    BSONObj newProjection = findCommand.getProjection();
    if (!findCommand.getSort().isEmpty() &&
        !findCommand.getSort()[query_request_helper::kNaturalSortField]) {
        BSONObjBuilder projectionBuilder;
        projectionBuilder.appendElements(findCommand.getProjection());
        projectionBuilder.append(AsyncResultsMerger::kSortKeyField, kSortKeyMetaProjection);
        newProjection = projectionBuilder.obj();
    }

    // There is no specified sort, and there is a GEO_NEAR node. This means we should merge sort
    // by the geoNearDistance. Request the projection {$sortKey: <geoNearDistance>} from the
    // shards.
    if (!query.getSortPattern() &&
        QueryPlannerCommon::hasNode(query.getPrimaryMatchExpression(), MatchExpression::GEO_NEAR)) {
        tassert(11052357, "Expected empty sort specification", findCommand.getSort().isEmpty());
        BSONObjBuilder projectionBuilder;
        projectionBuilder.appendElements(findCommand.getProjection());
        projectionBuilder.append(AsyncResultsMerger::kSortKeyField, kGeoNearDistanceMetaProjection);
        newProjection = projectionBuilder.obj();
    }

    std::unique_ptr<FindCommandRequest> newQR = std::make_unique<FindCommandRequest>(findCommand);
    newQR->setProjection(newProjection);
    newQR->setSkip(boost::none);
    newQR->setLimit(swNewLimit.getValue());

    // Even if the client sends us singleBatch=true, we may need to retrieve
    // multiple batches from a shard in order to return the single requested batch to the client.
    // Therefore, we must always send singleBatch=false to the shards.
    newQR->setSingleBatch(false);

    // Any expansion of the 'showRecordId' flag should have already happened on mongos.
    if (newQR->getShowRecordId())
        newQR->setShowRecordId(false);

    uassertStatusOK(query_request_helper::validateFindCommandRequest(*newQR));
    return std::move(newQR);
}

StatusWith<CursorResponse> ClusterFind::runGetMore(OperationContext* opCtx,
                                                   const GetMoreCommandRequest& cmd) {
    auto authzSession = AuthorizationSession::get(opCtx->getClient());
    NamespaceString nss(NamespaceStringUtil::deserialize(cmd.getDbName(), cmd.getCollection()));
    int64_t cursorId = cmd.getCommandParameter();

    auto pinnedCursor = checkOutCursorWithRetries(
        opCtx, cursorId, authzSession, GetMoreCommandRequest::kCommandParameterFieldName);
    if (!pinnedCursor.isOK()) {
        return pinnedCursor.getStatus();
    }

    // Bind the pinned cursor once. A rebuild below moves the replacement into this same
    // 'pinnedCursor', so this reference keeps tracking the current cursor.
    auto& cursor = pinnedCursor.getValue();

    tassert(11052358,
            fmt::format("Unexpected cursor id (pinned CursorId: {}, getMore CursorId: {})",
                        cursor.getCursorId(),
                        cursorId),
            cursorId == cursor.getCursorId());

    // Ensure cursor and getMore belong the same namespace.
    const auto genericCursor = cursor.toGenericCursor();
    if (const auto& cursorNss = genericCursor.getNs();
        cursorNss.has_value() && nss != cursorNss.get()) {
        cursor.returnCursor(ClusterCursorManager::CursorState::NotExhausted);
        return Status(ErrorCodes::Unauthorized,
                      str::stream()
                          << "Requested getMore on namespace '" << nss.toStringForErrorMsg()
                          << "', but cursor belongs to a different namespace "
                          << cursorNss->toStringForErrorMsg());
    }

    validateOperationSessionInfo(opCtx, cursorId, &cursor);

    // Ensure that the client still has the privileges to run the originating command.
    if (!authzSession->isAuthorizedForPrivileges(cursor->getOriginatingPrivileges())) {
        uasserted(ErrorCodes::Unauthorized,
                  str::stream() << "not authorized for getMore with cursor id " << cursorId);
    }

    // Set the originatingCommand object and the cursorID in CurOp.
    {
        CurOp::get(opCtx)->debug().nShards = cursor->getNumRemotes();
        CurOp::get(opCtx)->debug().cursorid = cursorId;
        CurOp::get(opCtx)->debug().isChangeStreamQuery = cursor->isChangeStreamCursor();
        if (cursor->isChangeStreamCursor()) {
            change_stream::recordCursorBatchSize(cmd.getBatchSize());
            // The getMore's maxTimeMS is the change stream cursor's maxAwaitTimeMS.
            change_stream::recordCursorMaxAwaitTimeMS(cmd.getMaxTimeMS());
        }
        std::lock_guard<Client> lk(*opCtx->getClient());
        CurOp::get(opCtx)->setShouldOmitDiagnosticInformation(
            lk, cursor->shouldOmitDiagnosticInformation());
        CurOp::get(opCtx)->setOriginatingCommand(lk, cursor->getOriginatingCommand());
        CurOp::get(opCtx)->setGenericCursor(lk, cursor.toGenericCursor());
    }

    ensureChangeStreamShardTargetingStillEnabled(cursor);
    ensureChangeStreamEndOfTransactionStillEnabled(cursor);

    // If the 'failGetMoreAfterCursorCheckout' failpoint is enabled, throw an exception with the
    // specified 'errorCode' value, or ErrorCodes::InternalError if 'errorCode' is omitted.
    failGetMoreAfterCursorCheckout.executeIf(
        [](const BSONObj& data) {
            auto errorCode = (data["errorCode"] ? data["errorCode"].safeNumberLong()
                                                : ErrorCodes::InternalError);
            uasserted(errorCode, "Hit the 'failGetMoreAfterCursorCheckout' failpoint");
        },
        [&opCtx, nss](const BSONObj& data) {
            auto dataForFailCommand =
                data.addField(BSON("failCommands" << BSON_ARRAY("getMore")).firstElement());
            auto* getMoreCommand = CommandHelpers::findCommand(opCtx, "getMore");
            return CommandHelpers::shouldActivateFailCommandFailPoint(
                dataForFailCommand, nss, getMoreCommand, opCtx->getClient());
        });

    // If the 'waitAfterPinningCursorBeforeGetMoreBatch' fail point is enabled, set the 'msg'
    // field of this operation's CurOp to signal that we've hit this point.
    if (MONGO_unlikely(waitAfterPinningCursorBeforeGetMoreBatch.shouldFail())) {
        CurOpFailpointHelpers::waitWhileFailPointEnabled(
            &waitAfterPinningCursorBeforeGetMoreBatch,
            opCtx,
            "waitAfterPinningCursorBeforeGetMoreBatch");
    }

    auto opCtxSetupStatus = setUpOperationContextStateForGetMore(opCtx, cmd, cursor);
    if (!opCtxSetupStatus.isOK()) {
        return opCtxSetupStatus;
    }

    std::vector<BSONObj> batch;
    FindCommon::BSONArrayResponseSizeTracker responseSizeTracker;
    long long batchSize = cmd.getBatchSize().value_or(0);
    auto cursorState = ClusterCursorManager::CursorState::NotExhausted;
    BSONObj postBatchResumeToken;
    bool stashedResult = false;
    bool invalidated = false;

    // Cleared when a transparent rebuild succeeds but the rebuilt stream closes without a
    // replacement cursor, so the logical stream is exhausted.
    bool rebuiltStreamRegisteredCursor = true;

    // The client's current resume position, used as the suppression point when the stream is
    // rebuilt after an end-of-transaction lookback, so delivered events are not re-emitted. Use
    // the token handed to the consumer, not the merger's live high-water mark, which can cover an
    // event held back in the stash; before any batch is returned the live token is still correct.
    BSONObj resumeToken = cursor->getResumeTokenForEndOfTransactionRebuild();
    if (resumeToken.isEmpty()) {
        resumeToken = cursor->getPostBatchResumeToken();
    }

    // If the 'waitWithPinnedCursorDuringGetMoreBatch' fail point is enabled, set the 'msg'
    // field of this operation's CurOp to signal that we've hit this point.
    if (MONGO_unlikely(waitWithPinnedCursorDuringGetMoreBatch.shouldFail())) {
        CurOpFailpointHelpers::waitWhileFailPointEnabled(&waitWithPinnedCursorDuringGetMoreBatch,
                                                         opCtx,
                                                         "waitWithPinnedCursorDuringGetMoreBatch");
    }

    // Outer loop: an end-of-transaction lookback kickback triggers an in-place rebuild under the
    // same cursor id and restarts the batch.
    while (true) {
        // The response size tracker mirrors the batch, so it is reset together with it.
        batch.clear();
        responseSizeTracker = FindCommon::BSONArrayResponseSizeTracker{};
        cursorState = ClusterCursorManager::CursorState::NotExhausted;
        postBatchResumeToken = BSONObj();
        stashedResult = false;
        invalidated = false;
        boost::optional<Timestamp> backfillFloor;

        while (!FindCommon::enoughForGetMore(batchSize, batch.size())) {
            StatusWith<ClusterQueryResult> next =
                Status{ErrorCodes::InternalError, "uninitialized cluster query result"};
            try {
                next = cursor->next();
            } catch (const ExceptionFor<ErrorCodes::CloseChangeStream>&) {
                // This exception is thrown when a $changeStream stage encounters an event
                // that invalidates the cursor. We should close the cursor and return without
                // error.
                cursorState = ClusterCursorManager::CursorState::Exhausted;
                break;
            } catch (const ExceptionFor<ErrorCodes::ChangeStreamInvalidated>& ex) {
                // This exception is thrown when a change-stream cursor is invalidated. Set the PBRT
                // to the resume token of the invalidating event, and mark the cursor response as
                // invalidated. We always expect to have ExtraInfo for this error code.
                const auto extraInfo = ex.extraInfo<ChangeStreamInvalidationInfo>();
                tassert(5493707, "Missing ChangeStreamInvalidationInfo on exception", extraInfo);

                postBatchResumeToken = extraInfo->getInvalidateResumeToken();
                cursorState = ClusterCursorManager::CursorState::Exhausted;
                invalidated = true;
                break;
            } catch (
                const ExceptionFor<ErrorCodes::ChangeStreamEndOfTransactionBackfillRequired>& ex) {
                // The synthesis stage needs to look back before the client's resume position to
                // reconstruct its accounting state; capture the floor and rebuild below.
                const auto info = ex.extraInfo<ChangeStreamEndOfTransactionBackfillRequiredInfo>();
                tassert(13878207,
                        "end-of-transaction backfill kickback is missing its extra info",
                        info);

                backfillFloor = info->getBackfillFrom();
                break;
            }

            if (!next.isOK()) {
                if (next.getStatus() == ErrorCodes::MaxTimeMSExpired &&
                    cursor->partialResultsReturned()) {
                    // Break to return partial results rather than return a MaxTimeMSExpired error
                    cursorState = ClusterCursorManager::CursorState::Exhausted;
                    LOGV2_DEBUG(
                        5746903,
                        0,
                        "Attempting to return partial results because MaxTimeMS expired and "
                        "the query set AllowPartialResults.");
                    break;
                }
                return next.getStatus();
            }

            if (next.getValue().isEOF()) {
                // We reached end-of-stream. If the cursor is not tailable, then we mark it as
                // exhausted. If it is tailable, usually we keep it open (i.e. "NotExhausted") even
                // when we reach end-of-stream. However, if all the remote cursors are exhausted,
                // there is no hope of returning data and thus we need to close the mongos cursor as
                // well.
                if (!cursor->isTailable() || cursor->remotesExhausted()) {
                    cursorState = ClusterCursorManager::CursorState::Exhausted;
                }
                break;
            }

            if (!responseSizeTracker.haveSpaceForNext(*next.getValue().getResult())) {
                cursor->queueResult(*next.getValue().getResult());
                stashedResult = true;
                break;
            }

            // As soon as we get a result, this operation no longer waits.
            awaitDataState(opCtx).shouldWaitForInserts = false;

            // Add doc to the batch.
            responseSizeTracker.add(*next.getValue().getResult());
            batch.push_back(std::move(*next.getValue().getResult()));

            // Update the postBatchResumeToken. For non-$changeStream aggregations, this will be
            // empty.
            postBatchResumeToken = cursor->getPostBatchResumeToken();
        }

        if (!backfillFloor) {
            break;
        }

        // Rebuild in place; the batch is refetched from the replacement cursor. If the rebuild
        // closes the stream without a replacement cursor, report it exhausted.
        auto outcome = performEndOfTransactionBackfillRebuild(
            opCtx, cmd, authzSession, cursorId, *backfillFloor, resumeToken, pinnedCursor, batch);
        if (!outcome.registeredReplacementCursor) {
            cursorState = ClusterCursorManager::CursorState::Exhausted;
            postBatchResumeToken = std::move(outcome.postBatchResumeToken);
            rebuiltStreamRegisteredCursor = false;
            break;
        }
    }

    // Check if the cursor is at EOF after filling the batch. This avoids keeping a cursor
    // that would immediately return no results on the next getMore.
    if (cursorState == ClusterCursorManager::CursorState::NotExhausted && !cursor->isTailable() &&
        cursor->isEOF()) {
        cursorState = ClusterCursorManager::CursorState::Exhausted;
    }

    // If the cursor has been exhausted, we will communicate this by returning a CursorId of zero.
    auto idToReturn =
        (cursorState == ClusterCursorManager::CursorState::Exhausted ? CursorId(0) : cursorId);

    // For empty batches, or in the case where the final result was added to the batch rather than
    // being stashed, we update the PBRT here to ensure that it is the most recent available.
    if (idToReturn && !stashedResult) {
        postBatchResumeToken = cursor->getPostBatchResumeToken();
    }

    // Record the token handed to the consumer with this batch, so a later end-of-transaction
    // rebuild suppresses only events already seen.
    if (idToReturn) {
        cursor->setResumeTokenForEndOfTransactionRebuild(postBatchResumeToken);
    }

    auto&& opDebug = CurOp::get(opCtx)->debug();
    // Set nReturned and whether the cursor has been exhausted.
    opDebug.cursorExhausted = (idToReturn == 0);
    opDebug.getAdditiveMetrics().nBatches = 1;
    CurOp::get(opCtx)->setEndOfOpMetrics(batch.size());
    if (opDebug.isChangeStreamQuery) {
        tassert(12552801,
                "expected a post batch resume token for change stream query on the sharded cluster",
                !postBatchResumeToken.isEmpty());
        opDebug.changeStreamMetrics.setOptime(
            ResumeToken::extractClusterTime(postBatchResumeToken));
    }

    // When the rebuilt stream closed without a cursor there is nothing pinned: the old cursor
    // was already deregistered as exhausted.
    bool partialResultsReturned = false;
    if (rebuiltStreamRegisteredCursor) {
        partialResultsReturned = cursor->partialResultsReturned();
        cursor->setLeftoverMaxTimeMicros(opCtx->getRemainingMaxTimeMicros());
        collectQueryStatsMongos(opCtx, cursor);

        // Upon successful completion, transfer ownership of the cursor back to the cursor manager.
        // If the cursor has been exhausted, the cursor manager will clean it up for us.
        cursor.returnCursor(cursorState);
    } else {
        // With no cursor to record from, record this getMore's query stats directly so the
        // terminal read is not dropped.
        collectQueryStatsMongosForClosedChangeStream(opCtx);
    }

    if (MONGO_unlikely(waitBeforeUnpinningOrDeletingCursorAfterGetMoreBatch.shouldFail())) {
        CurOpFailpointHelpers::waitWhileFailPointEnabled(
            &waitBeforeUnpinningOrDeletingCursorAfterGetMoreBatch,
            opCtx,
            "waitBeforeUnpinningOrDeletingCursorAfterGetMoreBatch");
    }

    auto atClusterTime = !opCtx->inMultiDocumentTransaction()
        ? repl::ReadConcernArgs::get(opCtx).getArgsAtClusterTime()
        : boost::none;
    return CursorResponse(nss,
                          idToReturn,
                          std::move(batch),
                          atClusterTime ? atClusterTime->asTimestamp()
                                        : boost::optional<Timestamp>{},
                          postBatchResumeToken,
                          boost::none,
                          boost::none,
                          boost::none,
                          boost::none,
                          boost::none,
                          partialResultsReturned,
                          invalidated);
}

}  // namespace mongo
