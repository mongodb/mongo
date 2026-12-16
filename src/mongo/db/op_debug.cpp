// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/op_debug.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/admission/ticketing/ticketholder_queue_stats.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/curop.h"
#include "mongo/db/curop_bson_helpers.h"
#include "mongo/db/profile_filter.h"
#include "mongo/db/query/plan_executor.h"
#include "mongo/db/query/plan_ranking/plan_selection_strategy.h"
#include "mongo/db/query/plan_summary_stats.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/query/query_settings/query_settings.h"
#include "mongo/db/query/query_stats/aggregated_metric.h"
#include "mongo/db/repl/local_oplog_info.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/shard_role/shard_catalog/raw_data_operation.h"
#include "mongo/logv2/log.h"
#include "mongo/rpc/metadata/client_metadata.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"

#include <string>
#include <string_view>

namespace mongo {
namespace {
using namespace std::literals::string_view_literals;
std::string_view getProtoString(int op) {
    if (op == dbMsg) {
        return "op_msg";
    } else if (op == dbQuery) {
        return "op_query";
    }
    MONGO_UNREACHABLE;
}

template <typename AppendCallback>
void addSingleSpillingStats(PlanSummaryStats::SpillingStage stage,
                            const SpillingStats& stats,
                            size_t sortTotalDataSizeBytes,
                            const AppendCallback& appendCallback) {
    // Attributes for logs don't support dynamically generated strings as attribute names, so we
    // have to hard-code all attribute names.
    switch (stage) {
        case PlanSummaryStats::SpillingStage::BUCKET_AUTO:
            appendCallback("bucketAutoSpills", static_cast<long long>(stats.getSpills()));
            appendCallback("bucketAutoSpilledBytes",
                           static_cast<long long>(stats.getSpilledBytes()));
            appendCallback("bucketAutoSpilledRecords",
                           static_cast<long long>(stats.getSpilledRecords()));
            appendCallback("bucketAutoSpilledDataStorageSize",
                           static_cast<long long>(stats.getSpilledDataStorageSize()));
            return;
        case PlanSummaryStats::SpillingStage::GEO_NEAR:
            appendCallback("geoNearSpills", static_cast<long long>(stats.getSpills()));
            appendCallback("geoNearSpilledBytes", static_cast<long long>(stats.getSpilledBytes()));
            appendCallback("geoNearSpilledRecords",
                           static_cast<long long>(stats.getSpilledRecords()));
            appendCallback("geoNearSpilledDataStorageSize",
                           static_cast<long long>(stats.getSpilledDataStorageSize()));
            return;
        case PlanSummaryStats::SpillingStage::GRAPH_LOOKUP:
            appendCallback("graphLookupSpills", static_cast<long long>(stats.getSpills()));
            appendCallback("graphLookupSpilledBytes",
                           static_cast<long long>(stats.getSpilledBytes()));
            appendCallback("graphLookupSpilledRecords",
                           static_cast<long long>(stats.getSpilledRecords()));
            appendCallback("graphLookupSpilledDataStorageSize",
                           static_cast<long long>(stats.getSpilledDataStorageSize()));
            return;
        case PlanSummaryStats::SpillingStage::GROUP:
            appendCallback("groupSpills", static_cast<long long>(stats.getSpills()));
            appendCallback("groupSpilledBytes", static_cast<long long>(stats.getSpilledBytes()));
            appendCallback("groupSpilledRecords",
                           static_cast<long long>(stats.getSpilledRecords()));
            appendCallback("groupSpilledDataStorageSize",
                           static_cast<long long>(stats.getSpilledDataStorageSize()));
            return;
        case PlanSummaryStats::SpillingStage::SET_WINDOW_FIELDS:
            appendCallback("setWindowFieldsSpills", static_cast<long long>(stats.getSpills()));
            appendCallback("setWindowFieldsSpilledBytes",
                           static_cast<long long>(stats.getSpilledBytes()));
            appendCallback("setWindowFieldsSpilledRecords",
                           static_cast<long long>(stats.getSpilledRecords()));
            appendCallback("setWindowFieldsSpilledDataStorageSize",
                           static_cast<long long>(stats.getSpilledDataStorageSize()));
            return;
        case PlanSummaryStats::SpillingStage::SORT:
            appendCallback("sortSpills", static_cast<long long>(stats.getSpills()));
            appendCallback("sortSpilledBytes", static_cast<long long>(stats.getSpilledBytes()));
            appendCallback("sortSpilledRecords", static_cast<long long>(stats.getSpilledRecords()));
            appendCallback("sortSpilledDataStorageSize",
                           static_cast<long long>(stats.getSpilledDataStorageSize()));
            // Extra sort-specific metric
            appendCallback("sortTotalDataSizeBytes",
                           static_cast<long long>(sortTotalDataSizeBytes));
            return;
        case PlanSummaryStats::SpillingStage::SPOOL:
            appendCallback("spoolSpills", static_cast<long long>(stats.getSpills()));
            appendCallback("spoolSpilledBytes", static_cast<long long>(stats.getSpilledBytes()));
            appendCallback("spoolSpilledRecords",
                           static_cast<long long>(stats.getSpilledRecords()));
            appendCallback("spoolSpilledDataStorageSize",
                           static_cast<long long>(stats.getSpilledDataStorageSize()));
            return;
        case PlanSummaryStats::SpillingStage::TEXT_OR:
            appendCallback("textOrSpills", static_cast<long long>(stats.getSpills()));
            appendCallback("textOrSpilledBytes", static_cast<long long>(stats.getSpilledBytes()));
            appendCallback("textOrSpilledRecords",
                           static_cast<long long>(stats.getSpilledRecords()));
            appendCallback("textOrSpilledDataStorageSize",
                           static_cast<long long>(stats.getSpilledDataStorageSize()));
            return;
        case PlanSummaryStats::SpillingStage::HASH_LOOKUP:
            appendCallback("hashLookupSpills", static_cast<long long>(stats.getSpills()));
            appendCallback("hashLookupSpilledBytes",
                           static_cast<long long>(stats.getSpilledBytes()));
            appendCallback("hashLookupSpilledRecords",
                           static_cast<long long>(stats.getSpilledRecords()));
            appendCallback("hashLookupSpilledDataStorageSize",
                           static_cast<long long>(stats.getSpilledDataStorageSize()));
            return;
        case PlanSummaryStats::SpillingStage::HASH_JOIN:
            appendCallback("hashJoinSpills", static_cast<long long>(stats.getSpills()));
            appendCallback("hashJoinSpilledBytes", static_cast<long long>(stats.getSpilledBytes()));
            appendCallback("hashJoinSpilledRecords",
                           static_cast<long long>(stats.getSpilledRecords()));
            appendCallback("hashJoinSpilledDataStorageSize",
                           static_cast<long long>(stats.getSpilledDataStorageSize()));
            return;
    }
    MONGO_UNREACHABLE_TASSERT(9851000);
}

template <typename AppendCallback>
void addSpillingStats(const absl::flat_hash_map<PlanSummaryStats::SpillingStage, SpillingStats>&
                          spillingStatsPerStage,
                      size_t sortTotalDataSizeBytes,
                      const AppendCallback& appendCallback) {
    for (const auto& [stage, stats] : spillingStatsPerStage) {
        addSingleSpillingStats(stage, stats, sortTotalDataSizeBytes, appendCallback);
    }
}
}  // namespace

#define OPDEBUG_TOSTRING_HELP(x) \
    if (x >= 0)                  \
    s << " " #x ":" << (x)
#define OPDEBUG_TOSTRING_HELP_BOOL(x) \
    if (x)                            \
    s << " " #x ":" << (x)
#define OPDEBUG_TOSTRING_HELP_ATOMIC(x, y) \
    if (auto __y = y.load(); __y > 0)      \
    s << " " x ":" << (__y)
#define OPDEBUG_TOSTRING_HELP_OPTIONAL(x, y) \
    if (y)                                   \
    s << " " x ":" << (*y)

#define OPDEBUG_TOATTR_HELP(x) \
    if (x >= 0)                \
    pAttrs->add(#x, x)
#define OPDEBUG_TOATTR_HELP_BOOL_NAMED(name, x) \
    if (x)                                      \
    pAttrs->add(name, x)
#define OPDEBUG_TOATTR_HELP_BOOL(x) OPDEBUG_TOATTR_HELP_BOOL_NAMED(#x, x)
#define OPDEBUG_TOATTR_HELP_ATOMIC(x, y) \
    if (auto __y = y.load(); __y > 0)    \
    pAttrs->add(x, __y)
#define OPDEBUG_TOATTR_HELP_OPTIONAL(x, y) \
    if (y)                                 \
    pAttrs->add(x, *y)

void OpDebug::report(OperationContext* opCtx,
                     const SingleThreadedLockStats* lockStats,
                     const SingleThreadedStorageMetrics& storageMetrics,
                     long long prepareReadConflicts,
                     const Date_t* operationDeadline,
                     logv2::DynamicAttributes* pAttrs) const {
    Client* client = opCtx->getClient();
    auto& curop = *CurOp::get(opCtx);
    auto flowControlStats = shard_role_details::getLocker(opCtx)->getFlowControlStats();

    if (iscommand) {
        pAttrs->add("type", "command");
    } else {
        pAttrs->add("type", networkOpToString(networkOp));
    }

    pAttrs->add("isFromUserConnection", client && client->isFromUserConnection());
    if (gFeatureFlagDedicatedPortForPriorityOperations.isEnabled()) {
        pAttrs->add("isFromPriorityPortConnection",
                    client && client->session() && client->session()->isConnectedToPriorityPort());
    }
    pAttrs->addDeepCopy("ns", toStringForLogging(curop.getNSS()));

    // Only include collectionType when it has been set at the command layer if this is a read
    // command. This is because we can't reliably know if we have view information attached to this
    // OpDebug without an indicator from the command layer. Non-read commands handle views
    // differently (i.e. they don't resolve them in the same way), and should be logged
    // unconditionally.
    if (collectionType || curop.getReadWriteType() != Command::ReadWriteType::kRead) {
        pAttrs->addDeepCopy("collectionType", getCollectionTypeFromNamespaceString(curop.getNSS()));
    }

    if (client) {
        if (auto clientMetadata = ClientMetadata::get(client)) {
            std::string_view appName = clientMetadata->getApplicationName();
            if (!appName.empty()) {
                pAttrs->add("appName", appName);
            }
        }
    }

    auto query = curop_bson_helpers::appendCommentField(opCtx, curop.opDescription());
    if (!query.isEmpty()) {
        if (auto&& queryShapeHash = getQueryShapeHash()) {
            pAttrs->addDeepCopy("queryShapeHash", queryShapeHash->toHexString());
        }
        if (iscommand) {
            const Command* curCommand = curop.getCommand();
            if (curCommand) {
                pAttrs->add("command", redact(snipCommandForLogging(curCommand, query)));
            } else {
                // Should not happen but we need to handle curCommand == NULL gracefully.
                // We don't know what the request payload is intended to be, so it might be
                // sensitive, and we don't know how to redact it properly without a 'Command*'.
                // So we just don't log it at all.
                pAttrs->add("command", "unrecognized");
            }
        } else {
            pAttrs->add("command", redact(query));
        }
    }
    pAttrs->add("opid", opCtx->getOpID());

    query_settings::addQuerySettingsToSlowLog(opCtx, *pAttrs);
    QueryKnobConfiguration::get(opCtx).addToSlowLog(opCtx, *pAttrs);

    auto originatingCommand = curop.originatingCommand();
    if (!originatingCommand.isEmpty()) {
        pAttrs->add("originatingCommand", redact(originatingCommand));
    }

    if (!curop.getPlanSummary().empty()) {
        pAttrs->addDeepCopy("planSummary", std::string{curop.getPlanSummary()});
    }
    const AdditiveMetrics& additiveMetrics = getAdditiveMetrics();
    if (additiveMetrics.planningTime.value_or(Microseconds{0}) > Microseconds::zero()) {
        pAttrs->add("planningTimeMicros",
                    durationCount<Microseconds>(getAdditiveMetrics().planningTime.value()));
    }

    if (estimatedCost) {
        pAttrs->add("estimatedCost", *estimatedCost);
    }

    if (estimatedCardinality) {
        pAttrs->add("estimatedCardinality", *estimatedCardinality);
    }

    if (prepareConflictDurationMillis > Milliseconds::zero()) {
        pAttrs->add("prepareConflictDuration", prepareConflictDurationMillis);
    }

    if (catalogCacheDatabaseLookupMillis > Milliseconds::zero()) {
        pAttrs->add("catalogCacheDatabaseLookupDuration", catalogCacheDatabaseLookupMillis);
    }

    if (catalogCacheCollectionLookupMillis > Milliseconds::zero()) {
        pAttrs->add("catalogCacheCollectionLookupDuration", catalogCacheCollectionLookupMillis);
    }

    if (catalogCacheIndexLookupMillis > Milliseconds::zero()) {
        pAttrs->add("catalogCacheIndexLookupDuration", catalogCacheIndexLookupMillis);
    }

    if (databaseVersionRefreshMillis > Milliseconds::zero()) {
        pAttrs->add("databaseVersionRefreshDuration", databaseVersionRefreshMillis);
    }

    if (placementVersionRefreshMillis > Milliseconds::zero()) {
        pAttrs->add("placementVersionRefreshDuration", placementVersionRefreshMillis);
    }

    if (auto totalOplogSlotDurationMicros =
            LocalOplogInfo::getOplogSlotTimeContext(opCtx).getTotalMicros();
        totalOplogSlotDurationMicros > Microseconds::zero()) {
        pAttrs->add("totalOplogSlotDuration", totalOplogSlotDurationMicros);
    }

    if (dataThroughputLastSecond) {
        pAttrs->add("dataThroughputLastSecondMBperSec", *dataThroughputLastSecond);
    }

    if (dataThroughputAverage) {
        pAttrs->add("dataThroughputAverageMBPerSec", *dataThroughputAverage);
    }

    if (!resolvedViews.empty()) {
        pAttrs->add("resolvedViews", getResolvedViewsInfo());
    }

    OPDEBUG_TOATTR_HELP(nShards);
    OPDEBUG_TOATTR_HELP(cursorid);
    if (mongotCursorId) {
        pAttrs->add("mongot", redact(makeMongotDebugStatsObject()));
    }

    if (!extensionMetrics.empty()) {
        pAttrs->add("extensionMetrics", extensionMetrics.serialize());
    }

    OPDEBUG_TOATTR_HELP_BOOL(exhaust);

    OPDEBUG_TOATTR_HELP_OPTIONAL("keysExamined", additiveMetrics.keysExamined);
    OPDEBUG_TOATTR_HELP_OPTIONAL("docsExamined", additiveMetrics.docsExamined);
    OPDEBUG_TOATTR_HELP_OPTIONAL("cursorStageReturned", additiveMetrics.cursorStageReturned);

    OPDEBUG_TOATTR_HELP_BOOL_NAMED("hasSortStage", additiveMetrics.hasSortStage);
    OPDEBUG_TOATTR_HELP_BOOL_NAMED("usedDisk", additiveMetrics.usedDisk);
    OPDEBUG_TOATTR_HELP_BOOL_NAMED("fromMultiPlanner", additiveMetrics.fromMultiPlanner);
    OPDEBUG_TOATTR_HELP_BOOL_NAMED("fromPlanCache", additiveMetrics.fromPlanCache.value_or(false));
    OPDEBUG_TOATTR_HELP_BOOL_NAMED("usedJoinOptimization", usedJoinOptimization);
    if (const auto& joinMetrics = joinOptimizationMetrics) {
        if (const auto& reason = joinMetrics->fallbackReason) {
            pAttrs->addDeepCopy("fallbackReason", join_ordering::toReasonName(*reason));
        }
    }
    if (replanReason) {
        bool replanned = true;
        OPDEBUG_TOATTR_HELP_BOOL(replanned);
        pAttrs->add("replanReason", redact(*replanReason));
    }
    OPDEBUG_TOATTR_HELP_OPTIONAL("nMatched", additiveMetrics.nMatched);
    OPDEBUG_TOATTR_HELP_OPTIONAL("nBatches", additiveMetrics.nBatches);
    OPDEBUG_TOATTR_HELP_OPTIONAL("nModified", additiveMetrics.nModified);
    OPDEBUG_TOATTR_HELP_OPTIONAL("ninserted", additiveMetrics.ninserted);
    OPDEBUG_TOATTR_HELP_OPTIONAL("ndeleted", additiveMetrics.ndeleted);
    OPDEBUG_TOATTR_HELP_OPTIONAL("nUpserted", additiveMetrics.nUpserted);
    OPDEBUG_TOATTR_HELP_BOOL(cursorExhausted);

    OPDEBUG_TOATTR_HELP_OPTIONAL("keysInserted", additiveMetrics.keysInserted);
    OPDEBUG_TOATTR_HELP_OPTIONAL("keysDeleted", additiveMetrics.keysDeleted);

    OPDEBUG_TOATTR_HELP_BOOL_NAMED("failedPlanningWithQuerySettings",
                                   failedPlanningWithQuerySettings);

    if (prepareReadConflicts > 0) {
        pAttrs->add("prepareReadConflicts", prepareReadConflicts);
    }

    if (storageMetrics.writeConflicts > 0) {
        pAttrs->add("writeConflicts", storageMetrics.writeConflicts);
    }

    if (storageMetrics.interruptResponseNs > 0) {
        pAttrs->add("storageInterruptResponseNanos", storageMetrics.interruptResponseNs);
    }

    if (storageMetrics.temporarilyUnavailableErrors > 0) {
        pAttrs->add("temporarilyUnavailableErrors", storageMetrics.temporarilyUnavailableErrors);
    }

    pAttrs->add("numYields", curop.numYields());
    OPDEBUG_TOATTR_HELP_OPTIONAL("nreturned", additiveMetrics.nreturned);

    addSpillingStats(spillingStatsPerStage,
                     sortTotalDataSizeBytes,
                     [&](const auto& name, const auto& value) { pAttrs->add(name, value); });

    if (int64_t inUseTrackedMemBytes = curop.getInUseTrackedMemoryBytes()) {
        pAttrs->add("inUseTrackedMemBytes", inUseTrackedMemBytes);
    }
    if (int64_t peakTrackedMemBytes = curop.getPeakTrackedMemoryBytes()) {
        pAttrs->add("peakTrackedMemBytes", peakTrackedMemBytes);
    }
    if (planCacheShapeHash) {
        // TODO SERVER-93305: Remove deprecated 'queryHash' usages.
        std::string planCacheShapeHashStr = zeroPaddedHex(*planCacheShapeHash);
        pAttrs->addDeepCopy("planCacheShapeHash", planCacheShapeHashStr);
        pAttrs->addDeepCopy("queryHash", planCacheShapeHashStr);
    }
    if (planCacheKey) {
        pAttrs->addDeepCopy("planCacheKey", zeroPaddedHex(*planCacheKey));
    }

    if (isChangeStreamQuery) {
        pAttrs->add("changeStreams", changeStreamMetrics.toBSON());
    }

    switch (queryFramework) {
        case PlanExecutor::QueryFramework::kClassicOnly:
        case PlanExecutor::QueryFramework::kClassicHybrid:
            pAttrs->add("queryFramework", "classic");
            break;
        case PlanExecutor::QueryFramework::kSBEOnly:
        case PlanExecutor::QueryFramework::kSBEHybrid:
            pAttrs->add("queryFramework", "sbe");
            break;
        case PlanExecutor::QueryFramework::kUnknown:
            break;
    }

    pAttrs->add("planRanker", getPlanSelectionStrategyName(getPlanSelectionStrategy()));

    if (!errInfo.isOK()) {
        pAttrs->add("ok", 0);
        if (!errInfo.reason().empty()) {
            pAttrs->add("errMsg", redact(errInfo.reason()));
        }
        pAttrs->addDeepCopy("errName", errInfo.codeString());
        pAttrs->add("errCode", static_cast<int>(errInfo.code()));
    }

    if (responseLength > 0) {
        pAttrs->add("reslen", responseLength);
    }

    if (lockStats) {
        BSONObjBuilder locks;
        lockStats->report(&locks);
        pAttrs->add("locks", locks.obj());
    }

    auto userAcquisitionStats = curop.getUserAcquisitionStats();
    if (userAcquisitionStats->shouldReportUserCacheAccessStats()) {
        BSONObjBuilder userCacheAcquisitionStatsBuilder;
        userAcquisitionStats->reportUserCacheAcquisitionStats(
            &userCacheAcquisitionStatsBuilder, opCtx->getServiceContext()->getTickSource());
        pAttrs->add("authorization", userCacheAcquisitionStatsBuilder.obj());
    }

    if (userAcquisitionStats->shouldReportLDAPOperationStats()) {
        BSONObjBuilder ldapOperationStatsBuilder;
        userAcquisitionStats->reportLdapOperationStats(&ldapOperationStatsBuilder,
                                                       opCtx->getServiceContext()->getTickSource());
        pAttrs->add("LDAPOperations", ldapOperationStatsBuilder.obj());
    }

    BSONObj flowControlObj = makeFlowControlObject(flowControlStats);
    if (flowControlObj.nFields() > 0) {
        pAttrs->add("flowControl", flowControlObj);
    }

    {
        const auto& readConcern = repl::ReadConcernArgs::get(opCtx);
        if (readConcern.isSpecified()) {
            pAttrs->add("readConcern", readConcern.toBSONInner());
        }
    }

    if (writeConcern && !writeConcern->usedDefaultConstructedWC) {
        pAttrs->add("writeConcern", writeConcern->toBSON());
    }

    if (writeConcernError) {
        pAttrs->add("writeConcernError", *writeConcernError);
    }

    if (waitForWriteConcernDurationMillis > Milliseconds::zero()) {
        pAttrs->add("waitForWriteConcernDuration", waitForWriteConcernDurationMillis);
    }

    if (storageStats) {
        pAttrs->add("storage", storageStats->toBSON());
    }

    if (spillStorageStats) {
        pAttrs->add("spillStorage", spillStorageStats->toBSON());
    }

    // Always report cpuNanos in rare cases that it is zero to facilitate testing that expects this
    // field to always exist.
    if (cpuTime >= Nanoseconds::zero()) {
        pAttrs->add("cpuNanos", durationCount<Nanoseconds>(cpuTime));
    }

    if (client && client->session()) {
        pAttrs->add("remote", client->session()->remote());
    }

    if (iscommand) {
        pAttrs->add("protocol", getProtoString(networkOp));
    }

    if (const auto& invocation = CommandInvocation::get(opCtx);
        invocation && invocation->isMirrored()) {
        const bool mirrored = true;
        OPDEBUG_TOATTR_HELP_BOOL(mirrored);
    }

    if (remoteOpWaitTime) {
        pAttrs->add("remoteOpWaitMillis", durationCount<Milliseconds>(*remoteOpWaitTime));
    }

    if (!curop.parent()) {
        pAttrs->add("numInterruptChecks", opCtx->numInterruptChecks());
        if (const auto* cpuStats = opCtx->overdueInterruptCheckStats()) {
            pAttrs->add("cpuTrackingEnabled", bool(cpuStats->cpuTimer));
        }

        const auto& admCtx = ExecutionAdmissionContext::get(opCtx);

        pAttrs->add("priorityLowered", admCtx.getPriorityLowered());
        pAttrs->add("wasMarkedNonDeprioritizable", admCtx.getMarkedNonDeprioritizable());

        // Note that we don't record delinquency stats around ticketing when in a
        // multi-document transaction, since operations within multi-document transactions hold
        // tickets for a long time by design and reporting them as delinquent will just create
        // noise in the data.
        const bool reportAcquisitions = !opCtx->inMultiDocumentTransaction();
        const auto* stats = opCtx->overdueInterruptCheckStats();
        if ((reportAcquisitions && admCtx.getDelinquentAcquisitions() > 0) ||
            (stats && stats->overdueInterruptChecks.loadRelaxed() > 0)) {
            BSONObjBuilder sub;
            appendDelinquentInfo(opCtx, sub, reportAcquisitions);
            pAttrs->add("delinquencyInfo", sub.obj());
        }
    }

    // Extract admission and execution control queueing stats from AdmissionContext stored on opCtx
    TicketHolderQueueStats queueingStats(opCtx);
    pAttrs->add("queues", queueingStats.toBson());

    // workingMillis should always be present for any operation
    // TODO (SERVER-103038) add `workingMillis` field only if it's value has been set.
    pAttrs->add("workingMillis", workingTimeMillis.count());

    // Measures the time from when the operation was killed to when it completed.
    if (auto killTime = opCtx->getKillTime()) {
        auto ts = opCtx->getServiceContext()->getTickSource();
        pAttrs->add(
            "interruptLatencyNanos",
            durationCount<Nanoseconds>(ts->ticksTo<Nanoseconds>(ts->getTicks() - killTime)));
    }

    if (operationDeadline != nullptr && *operationDeadline != Date_t::max()) {
        pAttrs->add("deadline", *operationDeadline);
    }

    // durationMicros and durationMillis should always be present for any operation
    const auto elapsedTimeTotal = CurOp::get(opCtx)->elapsedTimeTotal();
    pAttrs->add("durationMicros", durationCount<Microseconds>(elapsedTimeTotal));
    pAttrs->add("durationMillis", durationCount<Milliseconds>(elapsedTimeTotal));

    // ~~~~~~~~~~ NOTHING BELOW HERE ~~~~~~~~~~
    // We want durationMillis to be the last field to make it easier to find visually in slow query
    // logs.
}

void OpDebug::reportStorageStats(logv2::DynamicAttributes* pAttrs) const {
    if (storageStats) {
        pAttrs->add("storage", storageStats->toBSON());
    }
}

#define OPDEBUG_APPEND_NUMBER2(b, x, y) \
    if (y != -1)                        \
    (b).appendNumber(x, (y))
#define OPDEBUG_APPEND_NUMBER(b, x) OPDEBUG_APPEND_NUMBER2(b, #x, x)

#define OPDEBUG_APPEND_BOOL2(b, x, y) \
    if (y)                            \
    (b).appendBool(x, (y))
#define OPDEBUG_APPEND_BOOL(b, x) OPDEBUG_APPEND_BOOL2(b, #x, x)

#define OPDEBUG_APPEND_ATOMIC(b, x, y) \
    if (auto __y = y.load(); __y > 0)  \
    (b).appendNumber(x, __y)
#define OPDEBUG_APPEND_OPTIONAL(b, x, y) \
    if (y)                               \
    (b).appendNumber(x, (*y))

static constexpr size_t appendMaxElementSize = 50ull * 1024;

void OpDebug::append(OperationContext* opCtx,
                     const SingleThreadedLockStats& lockStats,
                     FlowControlTicketholder::CurOp flowControlStats,
                     const SingleThreadedStorageMetrics& storageMetrics,
                     long long prepareReadConflicts,
                     bool omitCommand,
                     BSONObjBuilder& b) const {
    auto& curop = *CurOp::get(opCtx);

    b.append("op", logicalOpToString(logicalOp));

    b.append("ns", curop.getNS());

    if (gFeatureFlagDedicatedPortForPriorityOperations.isEnabled()) {
        b.append("isFromPriorityPortConnection",
                 opCtx->getClient() && opCtx->getClient()->session() &&
                     opCtx->getClient()->session()->isConnectedToPriorityPort());
    }

    if (!omitCommand) {
        curop_bson_helpers::appendObjectTruncatingAsNecessary(
            "command",
            curop_bson_helpers::appendCommentField(opCtx, curop.opDescription()),
            appendMaxElementSize,
            b);

        auto originatingCommand = curop.originatingCommand();
        if (!originatingCommand.isEmpty()) {
            curop_bson_helpers::appendObjectTruncatingAsNecessary(
                "originatingCommand", originatingCommand, appendMaxElementSize, b);
        }
    }

    if (!resolvedViews.empty()) {
        appendResolvedViewsInfo(b);
    }

    b.appendNumber("opid", static_cast<long long>(opCtx->getOpID()));
    OPDEBUG_APPEND_NUMBER(b, nShards);
    OPDEBUG_APPEND_NUMBER(b, cursorid);
    if (mongotCursorId) {
        b.append("mongot", makeMongotDebugStatsObject());
    }

    if (!extensionMetrics.empty()) {
        b.append("extensionMetrics", extensionMetrics.serialize());
    }

    OPDEBUG_APPEND_BOOL(b, exhaust);

    const AdditiveMetrics& additiveMetrics = getAdditiveMetrics();
    OPDEBUG_APPEND_OPTIONAL(b, "keysExamined", additiveMetrics.keysExamined);
    OPDEBUG_APPEND_OPTIONAL(b, "docsExamined", additiveMetrics.docsExamined);
    OPDEBUG_APPEND_OPTIONAL(b, "cursorStageReturned", additiveMetrics.cursorStageReturned);

    if (int64_t inUseTrackedMemBytes = curop.getInUseTrackedMemoryBytes()) {
        b.append("inUseTrackedMemBytes", inUseTrackedMemBytes);
    }
    if (int64_t peakTrackedMemBytes = curop.getPeakTrackedMemoryBytes()) {
        b.append("peakTrackedMemBytes", peakTrackedMemBytes);
    }

    OPDEBUG_APPEND_BOOL2(b, "hasSortStage", additiveMetrics.hasSortStage);
    OPDEBUG_APPEND_BOOL2(b, "usedDisk", additiveMetrics.usedDisk);
    OPDEBUG_APPEND_BOOL2(b, "fromMultiPlanner", additiveMetrics.fromMultiPlanner);
    OPDEBUG_APPEND_BOOL2(b, "failedPlanningWithQuerySettings", failedPlanningWithQuerySettings);
    OPDEBUG_APPEND_BOOL2(b, "fromPlanCache", additiveMetrics.fromPlanCache.value_or(false));
    OPDEBUG_APPEND_BOOL2(b, "usedJoinOptimization", usedJoinOptimization);
    if (const auto& joinMetrics = joinOptimizationMetrics) {
        if (const auto& reason = joinMetrics->fallbackReason) {
            b.append("fallbackReason", join_ordering::toReasonName(*reason));
        }
    }
    if (replanReason) {
        bool replanned = true;
        OPDEBUG_APPEND_BOOL(b, replanned);
        b.append("replanReason", *replanReason);
    }
    OPDEBUG_APPEND_OPTIONAL(b, "nMatched", additiveMetrics.nMatched);
    OPDEBUG_APPEND_OPTIONAL(b, "nBatches", additiveMetrics.nBatches);
    OPDEBUG_APPEND_OPTIONAL(b, "nModified", additiveMetrics.nModified);
    OPDEBUG_APPEND_OPTIONAL(b, "ninserted", additiveMetrics.ninserted);
    OPDEBUG_APPEND_OPTIONAL(b, "ndeleted", additiveMetrics.ndeleted);
    OPDEBUG_APPEND_OPTIONAL(b, "nUpserted", additiveMetrics.nUpserted);
    OPDEBUG_APPEND_BOOL(b, cursorExhausted);

    OPDEBUG_APPEND_OPTIONAL(b, "keysInserted", additiveMetrics.keysInserted);
    OPDEBUG_APPEND_OPTIONAL(b, "keysDeleted", additiveMetrics.keysDeleted);
    if (prepareReadConflicts > 0) {
        b.append("prepareReadConflicts", prepareReadConflicts);
    }
    if (storageMetrics.writeConflicts > 0) {
        b.append("writeConflicts", storageMetrics.writeConflicts);
    }
    if (storageMetrics.interruptResponseNs > 0) {
        b.append("storageInterruptResponseNanos", storageMetrics.interruptResponseNs);
    }
    if (storageMetrics.temporarilyUnavailableErrors > 0) {
        b.append("temporarilyUnavailableErrors", storageMetrics.temporarilyUnavailableErrors);
    }

    OPDEBUG_APPEND_OPTIONAL(b, "dataThroughputLastSecond", dataThroughputLastSecond);
    OPDEBUG_APPEND_OPTIONAL(b, "dataThroughputAverage", dataThroughputAverage);

    b.appendNumber("numYield", curop.numYields());
    OPDEBUG_APPEND_OPTIONAL(b, "nreturned", additiveMetrics.nreturned);

    if (!curop.parent()) {
        b.append("numInterruptChecks", opCtx->numInterruptChecks());
        if (const auto* cpuStats = opCtx->overdueInterruptCheckStats()) {
            b.append("cpuTrackingEnabled", bool(cpuStats->cpuTimer));
        }

        const bool reportAcquisitions = !opCtx->inMultiDocumentTransaction();
        const auto& admCtx = ExecutionAdmissionContext::get(opCtx);
        const auto* stats = opCtx->overdueInterruptCheckStats();
        if ((reportAcquisitions && admCtx.getDelinquentAcquisitions() > 0) ||
            (stats && stats->overdueInterruptChecks.loadRelaxed() > 0)) {
            BSONObjBuilder sub;
            appendDelinquentInfo(opCtx, sub, reportAcquisitions);
            b.append("delinquencyInfo", sub.obj());
        }
    }

    addSpillingStats(spillingStatsPerStage,
                     sortTotalDataSizeBytes,
                     [&](const auto& name, const auto& value) { b.append(name, value); });

    if (planCacheShapeHash) {
        // TODO SERVER-93305: Remove deprecated 'queryHash' usages.
        std::string planCacheShapeHashStr = zeroPaddedHex(*planCacheShapeHash);
        b.append("planCacheShapeHash", planCacheShapeHashStr);
        b.append("queryHash", planCacheShapeHashStr);
    }
    if (planCacheKey) {
        b.append("planCacheKey", zeroPaddedHex(*planCacheKey));
    }
    if (auto&& queryShapeHash = getQueryShapeHash()) {
        b.append("queryShapeHash", queryShapeHash->toHexString());
    }
    // TODO: SERVER-136425 will allow to migrate to the common helper reading
    // from lifespan decoration (like in addQuerySettingsToSlowLog)
    if (const auto settings = getQuerySettings().toBSON(); !settings.isEmpty()) {
        b.append("querySettings", settings);
    }

    if (isChangeStreamQuery) {
        b.append("changeStreams", changeStreamMetrics.toBSON());
    }

    switch (queryFramework) {
        case PlanExecutor::QueryFramework::kClassicOnly:
        case PlanExecutor::QueryFramework::kClassicHybrid:
            b.append("queryFramework", "classic");
            break;
        case PlanExecutor::QueryFramework::kSBEOnly:
        case PlanExecutor::QueryFramework::kSBEHybrid:
            b.append("queryFramework", "sbe");
            break;
        case PlanExecutor::QueryFramework::kUnknown:
            break;
    }

    b.append("planRanker", getPlanSelectionStrategyName(getPlanSelectionStrategy()));

    {
        BSONObjBuilder locks(b.subobjStart("locks"));
        lockStats.report(&locks);
    }

    {
        auto userAcquisitionStats = curop.getUserAcquisitionStats();
        if (userAcquisitionStats->shouldReportUserCacheAccessStats()) {
            BSONObjBuilder userCacheAcquisitionStatsBuilder(b.subobjStart("authorization"));
            userAcquisitionStats->reportUserCacheAcquisitionStats(
                &userCacheAcquisitionStatsBuilder, opCtx->getServiceContext()->getTickSource());
        }

        if (userAcquisitionStats->shouldReportLDAPOperationStats()) {
            BSONObjBuilder ldapOperationStatsBuilder(b.subobjStart("LDAPOperations"));
            userAcquisitionStats->reportLdapOperationStats(
                &ldapOperationStatsBuilder, opCtx->getServiceContext()->getTickSource());
        }
    }

    {
        BSONObj flowControlMetrics = makeFlowControlObject(flowControlStats);
        BSONObjBuilder flowControlBuilder(b.subobjStart("flowControl"));
        flowControlBuilder.appendElements(flowControlMetrics);
    }

    {
        const auto& readConcern = repl::ReadConcernArgs::get(opCtx);
        if (readConcern.isSpecified()) {
            readConcern.appendInfo(&b);
        }
    }

    if (writeConcern && !writeConcern->usedDefaultConstructedWC) {
        b.append("writeConcern", writeConcern->toBSON());
    }

    if (writeConcernError) {
        b.append("writeConcernError", *writeConcernError);
    }

    if (waitForWriteConcernDurationMillis > Milliseconds::zero()) {
        b.append("waitForWriteConcernDuration",
                 durationCount<Milliseconds>(waitForWriteConcernDurationMillis));
    }

    if (storageStats) {
        BSONObjBuilder storageBuilder(b.subobjStart("storage"));
        storageStats->appendToBsonObjBuilder(storageBuilder);
    }

    if (spillStorageStats) {
        BSONObjBuilder spillStorageBuilder(b.subobjStart("spillStorage"));
        spillStorageStats->appendToBsonObjBuilder(spillStorageBuilder);
    }

    if (!errInfo.isOK()) {
        b.appendNumber("ok", 0.0);
        if (!errInfo.reason().empty()) {
            b.append("errMsg", errInfo.reason());
        }
        b.append("errName", ErrorCodes::errorString(errInfo.code()));
        b.append("errCode", errInfo.code());
    }

    OPDEBUG_APPEND_NUMBER(b, responseLength);
    if (iscommand) {
        b.append("protocol", getProtoString(networkOp));
    }

    if (remoteOpWaitTime) {
        b.append("remoteOpWaitMillis", durationCount<Milliseconds>(*remoteOpWaitTime));
    }

    // Always log cpuNanos in rare cases that it is zero to facilitate testing that expects this
    // field to always exist.
    if (cpuTime >= Nanoseconds::zero()) {
        b.appendNumber("cpuNanos", durationCount<Nanoseconds>(cpuTime));
    }

    // Extract admission and execution control queueing stats from AdmissionContext stored on opCtx
    b.append("queues", TicketHolderQueueStats(opCtx).toBson());

    // millis/micros should always be present for any operation
    b.appendNumber(
        "millis",
        durationCount<Milliseconds>(additiveMetrics.executionTime.value_or(Microseconds{0})));
    b.appendNumber(
        "micros",
        durationCount<Microseconds>(additiveMetrics.executionTime.value_or(Microseconds{0})));

    if (!curop.getPlanSummary().empty()) {
        b.append("planSummary", curop.getPlanSummary());
    }

    if (additiveMetrics.planningTime.value_or(Microseconds{0}) > Microseconds::zero()) {
        b.appendNumber("planningTimeMicros",
                       durationCount<Microseconds>(additiveMetrics.planningTime.value()));
    }

    OPDEBUG_APPEND_OPTIONAL(b, "estimatedCost", estimatedCost);

    OPDEBUG_APPEND_OPTIONAL(b, "estimatedCardinality", estimatedCardinality);

    if (auto totalOplogSlotDurationMicros =
            LocalOplogInfo::getOplogSlotTimeContext(opCtx).getTotalMicros();
        totalOplogSlotDurationMicros > Microseconds::zero()) {
        b.appendNumber("totalOplogSlotDurationMicros",
                       durationCount<Microseconds>(totalOplogSlotDurationMicros));
    }

    if (!execStats.isEmpty()) {
        b.append("execStats", std::move(execStats));
    }

    // Measures the time from when the operation was killed to when it completed.
    if (auto killTime = opCtx->getKillTime()) {
        auto ts = opCtx->getServiceContext()->getTickSource();
        b.appendNumber(
            "interruptLatencyNanos",
            durationCount<Nanoseconds>(ts->ticksTo<Nanoseconds>(ts->getTicks() - killTime)));
    }

    if (auto deadline = opCtx->getDeadline(); deadline != Date_t::max()) {
        b.appendDate("deadline", deadline);
    }
}

void OpDebug::appendUserInfo(const CurOp& c,
                             BSONObjBuilder& builder,
                             AuthorizationSession* authSession) {
    BSONArrayBuilder allUsers(builder.subarrayStart("allUsers"));
    auto name = authSession->getAuthenticatedUserName();
    if (name) {
        name->serializeToBSON(&allUsers);
    }
    allUsers.doneFast();

    builder.append("user", name ? name->getDisplayName() : "");
}

void OpDebug::appendDelinquentInfo(OperationContext* opCtx,
                                   BSONObjBuilder& bob,
                                   bool reportAcquisitions) {
    const auto& admCtx = ExecutionAdmissionContext::get(opCtx);
    if (reportAcquisitions && admCtx.getDelinquentAcquisitions() > 0) {
        bob.append("totalDelinquentAcquisitions", admCtx.getDelinquentAcquisitions());
        bob.append("totalAcquisitionDelinquencyMillis",
                   admCtx.getTotalAcquisitionDelinquencyMillis());
        bob.append("maxAcquisitionDelinquencyMillis", admCtx.getMaxAcquisitionDelinquencyMillis());
    }

    if (auto* stats = opCtx->overdueInterruptCheckStats();
        stats && stats->overdueInterruptChecks.loadRelaxed() > 0) {
        bob.append("overdueInterruptChecks", stats->overdueInterruptChecks.loadRelaxed());
        bob.append("overdueInterruptTotalMillis",
                   durationCount<Milliseconds>(stats->overdueAccumulator.loadRelaxed()));
        const auto maxOverdue = stats->maxOverdue();
        bob.append("overdueInterruptApproxMaxMillis",
                   durationCount<Milliseconds>(maxOverdue.overdue));
        if (stats->cpuTimer) {
            bob.append("interruptDelinquencyCpuMicros",
                       durationCount<Microseconds>(stats->cpu.total.loadRelaxed()));
            bob.append("maxInterruptDelinquencyCpuMicros",
                       durationCount<Microseconds>(stats->cpu.max.loadRelaxed()));
            if (maxOverdue.cpuElapsed) {
                bob.append("cpuTimeAtMaxInterruptDelinquencyMicros",
                           durationCount<Microseconds>(*maxOverdue.cpuElapsed));
            }
        }
    }
}

std::function<BSONObj(OpDebug::AppendArgs)> OpDebug::appendStaged(OperationContext* opCtx,
                                                                  StringSet requestedFields,
                                                                  bool needWholeDocument) {
    // This function is analogous to OpDebug::append. The main difference is that append() does
    // the work of building BSON right away, while appendStaged() stages the work to be done
    // later. It returns a std::function that builds BSON when called.

    // The other difference is that appendStaged can avoid building BSON for unneeded fields.
    // requestedFields is a set of top-level field names; any fields beyond this list may be
    // omitted. This also lets us uassert if the caller asks for an unsupported field.

    // Each piece of the result is a function that appends to a BSONObjBuilder.
    // Before returning, we encapsulate the result in a simpler function that returns a BSONObj.
    using Piece = std::function<void(OpDebug::AppendArgs, BSONObjBuilder&)>;
    std::vector<Piece> pieces;

    // For convenience, the callback that handles each field gets the fieldName as an extra arg.
    using Callback = std::function<void(const char*, OpDebug::AppendArgs, BSONObjBuilder&)>;

    // Helper to check for the presence of a field in the StringSet, and remove it.
    // At the end of this method, anything left in the StringSet is a field we don't know
    // how to handle.
    auto needs = [&](const char* fieldName) {
        bool val = needWholeDocument || requestedFields.count(fieldName) > 0;
        requestedFields.erase(fieldName);
        return val;
    };
    auto addIfNeeded = [&](const char* fieldName, Callback cb) {
        if (needs(fieldName)) {
            pieces.push_back([fieldName = fieldName, cb = std::move(cb)](auto args, auto& b) {
                cb(fieldName, args, b);
            });
        }
    };

    addIfNeeded("ts", [](auto field, auto args, auto& b) { b.append(field, Date_t::now()); });
    addIfNeeded("client", [](auto field, auto args, auto& b) {
        b.append(field, args.opCtx->getClient()->clientAddress());
    });
    addIfNeeded("appName", [](auto field, auto args, auto& b) {
        if (auto clientMetadata = ClientMetadata::get(args.opCtx->getClient())) {
            auto appName = clientMetadata->getApplicationName();
            if (!appName.empty()) {
                b.append(field, appName);
            }
        }
    });
    bool needsAllUsers = needs("allUsers");
    bool needsUser = needs("user");
    if (needsAllUsers || needsUser) {
        pieces.push_back([](auto args, auto& b) {
            AuthorizationSession* authSession = AuthorizationSession::get(args.opCtx->getClient());
            appendUserInfo(args.curop, b, authSession);
        });
    }

    addIfNeeded("op", [](auto field, auto args, auto& b) {
        b.append(field, logicalOpToString(args.op.logicalOp));
    });
    addIfNeeded("ns", [](auto field, auto args, auto& b) { b.append(field, args.curop.getNS()); });

    addIfNeeded("isFromPriorityPortConnection", [](auto field, auto args, auto& b) {
        bool isFromPriorityConnection = args.opCtx->getClient() &&
            args.opCtx->getClient()->session() &&
            args.opCtx->getClient()->session()->isConnectedToPriorityPort();
        b.append(field, isFromPriorityConnection);
    });

    addIfNeeded("command", [](auto field, auto args, auto& b) {
        curop_bson_helpers::appendObjectTruncatingAsNecessary(
            field,
            curop_bson_helpers::appendCommentField(args.opCtx, args.curop.opDescription()),
            appendMaxElementSize,
            b);
    });

    addIfNeeded("originatingCommand", [](auto field, auto args, auto& b) {
        auto originatingCommand = args.curop.originatingCommand();
        if (!originatingCommand.isEmpty()) {
            curop_bson_helpers::appendObjectTruncatingAsNecessary(
                field, originatingCommand, appendMaxElementSize, b);
        }
    });

    addIfNeeded("opid", [](auto field, auto args, auto& b) {
        // We don't need to use the macro here because getOpID() is guaranteed to return an unsigned
        // integer.
        b.appendNumber(field, static_cast<long long>(args.opCtx->getOpID()));
    });
    addIfNeeded("nShards", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_NUMBER2(b, field, args.op.nShards);
    });
    addIfNeeded("cursorid", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_NUMBER2(b, field, args.op.cursorid);
    });
    addIfNeeded("mongot", [](auto field, auto args, auto& b) {
        if (args.op.mongotCursorId) {
            b.append(field, args.op.makeMongotDebugStatsObject());
        }
    });
    addIfNeeded("idLookupSuccessRate", [](auto field, auto args, auto& b) {
        if (args.op.searchIdLookupMetrics) {
            b.append(field, args.op.searchIdLookupMetrics->getIdLookupSuccessRate());
        }
    });
    addIfNeeded("docsSeenByIdLookup", [](auto field, auto args, auto& b) {
        if (args.op.searchIdLookupMetrics) {
            b.append(field, args.op.searchIdLookupMetrics->getDocsSeenByIdLookup());
        }
    });
    addIfNeeded("docsReturnedByIdLookup", [](auto field, auto args, auto& b) {
        if (args.op.searchIdLookupMetrics) {
            b.append(field, args.op.searchIdLookupMetrics->getDocsReturnedByIdLookup());
        }
    });
    addIfNeeded("extensionMetrics", [](auto field, auto args, auto& b) {
        if (!args.op.extensionMetrics.empty()) {
            b.append(field, args.op.extensionMetrics.serialize());
        }
    });
    addIfNeeded("exhaust", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_BOOL2(b, field, args.op.exhaust);
    });

    addIfNeeded("keysExamined", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.getAdditiveMetrics().keysExamined);
    });
    addIfNeeded("docsExamined", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.getAdditiveMetrics().docsExamined);
    });
    addIfNeeded("cursorStageReturned", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.getAdditiveMetrics().cursorStageReturned);
    });
    addIfNeeded("hasSortStage", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_BOOL2(b, field, args.op.getAdditiveMetrics().hasSortStage);
    });
    addIfNeeded("usedDisk", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_BOOL2(b, field, args.op.getAdditiveMetrics().usedDisk);
    });
    addIfNeeded("fromMultiPlanner", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_BOOL2(b, field, args.op.getAdditiveMetrics().fromMultiPlanner);
    });
    addIfNeeded("fromPlanCache", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_BOOL2(b, field, args.op.getAdditiveMetrics().fromPlanCache.value_or(false));
    });
    addIfNeeded("usedJoinOptimization", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_BOOL2(b, field, args.op.usedJoinOptimization);
    });
    addIfNeeded("fallbackReason", [](auto field, auto args, auto& b) {
        if (const auto& joinMetrics = args.op.joinOptimizationMetrics) {
            if (const auto& reason = joinMetrics->fallbackReason) {
                b.append(field, join_ordering::toReasonName(*reason));
            }
        }
    });
    addIfNeeded("replanned", [](auto field, auto args, auto& b) {
        if (args.op.replanReason) {
            OPDEBUG_APPEND_BOOL2(b, field, true);
        }
    });
    addIfNeeded("replanReason", [](auto field, auto args, auto& b) {
        if (args.op.replanReason) {
            b.append(field, *args.op.replanReason);
        }
    });
    addIfNeeded("nMatched", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.getAdditiveMetrics().nMatched);
    });
    addIfNeeded("nBatches", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.getAdditiveMetrics().nBatches);
    });
    addIfNeeded("nModified", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.getAdditiveMetrics().nModified);
    });
    addIfNeeded("ninserted", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.getAdditiveMetrics().ninserted);
    });
    addIfNeeded("ndeleted", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.getAdditiveMetrics().ndeleted);
    });
    addIfNeeded("nUpserted", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.getAdditiveMetrics().nUpserted);
    });
    addIfNeeded("cursorExhausted", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_BOOL2(b, field, args.op.cursorExhausted);
    });

    addIfNeeded("keysInserted", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.getAdditiveMetrics().keysInserted);
    });
    addIfNeeded("keysDeleted", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.getAdditiveMetrics().keysDeleted);
    });

    addIfNeeded("prepareReadConflicts", [](auto field, auto args, auto& b) {
        if (auto n = args.curop.getPrepareReadConflicts(); n > 0) {
            b.append(field, n);
        }
    });

    addIfNeeded("writeConflicts", [](auto field, auto args, auto& b) {
        const auto& storageMetrics = args.curop.getOperationStorageMetrics();

        if (storageMetrics.writeConflicts > 0) {
            b.append(field, storageMetrics.writeConflicts);
        }
    });

    addIfNeeded("temporarilyUnavailableErrors", [](auto field, auto args, auto& b) {
        const auto& storageMetrics = args.curop.getOperationStorageMetrics();

        if (storageMetrics.temporarilyUnavailableErrors > 0) {
            b.append(field, storageMetrics.temporarilyUnavailableErrors);
        }
    });

    addIfNeeded("dataThroughputLastSecond", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.dataThroughputLastSecond);
    });
    addIfNeeded("dataThroughputAverage", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.dataThroughputAverage);
    });

    addIfNeeded("numYield", [](auto field, auto args, auto& b) {
        b.appendNumber(field, args.curop.numYields());
    });
    addIfNeeded("nreturned", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.getAdditiveMetrics().nreturned);
    });
    addIfNeeded("numInterruptChecks", [](auto field, auto args, auto& b) {
        if (!args.curop.parent()) {
            b.append(field, args.opCtx->numInterruptChecks());
        }
    });
    addIfNeeded("cpuTrackingEnabled", [](auto field, auto args, auto& b) {
        if (!args.curop.parent()) {
            if (const auto* stats = args.opCtx->overdueInterruptCheckStats()) {
                b.append(field, bool(stats->cpuTimer));
            }
        }
    });
    addIfNeeded("delinquencyInfo", [](auto field, auto args, auto& b) {
        if (!args.curop.parent()) {
            const bool reportAcquisitions = !args.opCtx->inMultiDocumentTransaction();
            const auto& admCtx = ExecutionAdmissionContext::get(args.opCtx);
            const auto* stats = args.opCtx->overdueInterruptCheckStats();
            if ((reportAcquisitions && admCtx.getDelinquentAcquisitions() > 0) ||
                (stats && stats->overdueInterruptChecks.loadRelaxed() > 0)) {
                BSONObjBuilder sub;
                appendDelinquentInfo(args.opCtx, sub, reportAcquisitions);
                b.append(field, sub.obj());
            }
        }
    });

    addIfNeeded("planCacheShapeHash", [](auto field, auto args, auto& b) {
        if (args.op.planCacheShapeHash) {
            b.append(field, zeroPaddedHex(*args.op.planCacheShapeHash));
        }
    });
    // TODO SERVER-93305: Remove deprecated 'queryHash' usages.
    addIfNeeded("queryHash", [](auto field, auto args, auto& b) {
        if (args.op.planCacheShapeHash) {
            b.append(field, zeroPaddedHex(*args.op.planCacheShapeHash));
        }
    });
    addIfNeeded("planCacheKey", [](auto field, auto args, auto& b) {
        if (args.op.planCacheKey) {
            b.append(field, zeroPaddedHex(*args.op.planCacheKey));
        }
    });
    addIfNeeded("queryShapeHash", [&](auto field, auto args, auto& b) {
        if (auto&& hash = args.op.getQueryShapeHash()) {
            b.append(field, hash->toHexString());
        }
    });
    addIfNeeded("querySettings", [](auto field, auto args, auto& b) {
        if (const auto settings = args.op.getQuerySettings().toBSON(); !settings.isEmpty()) {
            b.append(field, settings);
        }
    });

    addIfNeeded("queryFramework", [](auto field, auto args, auto& b) {
        switch (args.op.queryFramework) {
            case PlanExecutor::QueryFramework::kClassicOnly:
            case PlanExecutor::QueryFramework::kClassicHybrid:
                b.append("queryFramework", "classic");
                break;
            case PlanExecutor::QueryFramework::kSBEOnly:
            case PlanExecutor::QueryFramework::kSBEHybrid:
                b.append("queryFramework", "sbe");
                break;
            case PlanExecutor::QueryFramework::kUnknown:
                break;
        }
    });

    addIfNeeded("planRanker", [](auto field, auto args, auto& b) {
        b.append("planRanker", getPlanSelectionStrategyName(args.op.getPlanSelectionStrategy()));
    });

    addIfNeeded("locks", [](auto field, auto args, auto& b) {
        auto lockerInfo =
            shard_role_details::getLocker(args.opCtx)->getLockerInfo(args.curop.getLockStatsBase());
        BSONObjBuilder locks(b.subobjStart(field));
        lockerInfo.stats.report(&locks);
    });

    addIfNeeded("authorization", [](auto field, auto args, auto& b) {
        auto userAcquisitionStats = args.curop.getUserAcquisitionStats();
        if (userAcquisitionStats->shouldReportUserCacheAccessStats()) {
            BSONObjBuilder userCacheAcquisitionStatsBuilder(b.subobjStart(field));
            userAcquisitionStats->reportUserCacheAcquisitionStats(
                &userCacheAcquisitionStatsBuilder,
                args.opCtx->getServiceContext()->getTickSource());
        }
    });

    addIfNeeded("LDAPOperations", [](auto field, auto args, auto& b) {
        auto userAcquisitionStats = args.curop.getUserAcquisitionStats();
        if (userAcquisitionStats->shouldReportLDAPOperationStats()) {
            BSONObjBuilder ldapOperationStatsBuilder(b.subobjStart(field));
            userAcquisitionStats->reportLdapOperationStats(
                &ldapOperationStatsBuilder, args.opCtx->getServiceContext()->getTickSource());
        }
    });

    addIfNeeded("flowControl", [](auto field, auto args, auto& b) {
        BSONObj flowControlMetrics =
            makeFlowControlObject(shard_role_details::getLocker(args.opCtx)->getFlowControlStats());
        BSONObjBuilder flowControlBuilder(b.subobjStart(field));
        flowControlBuilder.appendElements(flowControlMetrics);
    });

    addIfNeeded("writeConcern", [](auto field, auto args, auto& b) {
        if (args.op.writeConcern && !args.op.writeConcern->usedDefaultConstructedWC) {
            b.append(field, args.op.writeConcern->toBSON());
        }
    });

    addIfNeeded("storage", [](auto field, auto args, auto& b) {
        if (args.op.storageStats) {
            b.append(field, args.op.storageStats->toBSON());
        }
    });

    addIfNeeded("spillStorage", [](auto field, auto args, auto& b) {
        if (args.op.spillStorageStats) {
            b.append(field, args.op.spillStorageStats->toBSON());
        }
    });

    // Don't short-circuit: call needs() for every supported field, so that at the end we can
    // uassert that no unsupported fields were requested.
    bool needsOk = needs("ok");
    bool needsErrMsg = needs("errMsg");
    bool needsErrName = needs("errName");
    bool needsErrCode = needs("errCode");
    if (needsOk || needsErrMsg || needsErrName || needsErrCode) {
        pieces.push_back([](auto args, auto& b) {
            if (!args.op.errInfo.isOK()) {
                b.appendNumber("ok", 0.0);
                if (!args.op.errInfo.reason().empty()) {
                    b.append("errMsg", args.op.errInfo.reason());
                }
                b.append("errName", ErrorCodes::errorString(args.op.errInfo.code()));
                b.append("errCode", args.op.errInfo.code());
            }
        });
    }

    addIfNeeded("responseLength", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_NUMBER2(b, field, args.op.responseLength);
    });

    addIfNeeded("protocol", [](auto field, auto args, auto& b) {
        if (args.op.iscommand) {
            b.append(field, getProtoString(args.op.networkOp));
        }
    });

    addIfNeeded("remoteOpWaitMillis", [](auto field, auto args, auto& b) {
        if (args.op.remoteOpWaitTime) {
            b.append(field, durationCount<Milliseconds>(*args.op.remoteOpWaitTime));
        }
    });

    addIfNeeded("cpuNanos", [](auto field, auto args, auto& b) {
        // Always report cpuNanos in rare cases that it is zero to facilitate testing that expects
        // this field to always exist.
        if (args.op.cpuTime >= Nanoseconds::zero()) {
            b.appendNumber(field, durationCount<Nanoseconds>(args.op.cpuTime));
        }
    });

    addIfNeeded("queues", [](auto field, auto args, auto& b) {
        b.append(field, TicketHolderQueueStats(args.opCtx).toBson());
    });

    // millis and durationMillis are the same thing. This is one of the few inconsistencies between
    // the profiler (OpDebug::append) and the log file (OpDebug::report), so for the profile filter
    // we support both names. Similarly, micros and durationMicros are both supported.
    addIfNeeded("millis", [](auto field, auto args, auto& b) {
        b.appendNumber(field, durationCount<Milliseconds>(args.curop.elapsedTimeTotal()));
    });
    addIfNeeded("durationMillis", [](auto field, auto args, auto& b) {
        b.appendNumber(field, durationCount<Milliseconds>(args.curop.elapsedTimeTotal()));
    });
    addIfNeeded("micros", [](auto field, auto args, auto& b) {
        b.appendNumber(field, durationCount<Microseconds>(args.curop.elapsedTimeTotal()));
    });
    addIfNeeded("durationMicros", [](auto field, auto args, auto& b) {
        b.appendNumber(field, durationCount<Microseconds>(args.curop.elapsedTimeTotal()));
    });

    addIfNeeded("workingMillis", [](auto field, auto args, auto& b) {
        b.appendNumber(
            field,
            durationCount<Milliseconds>(
                args.op.getAdditiveMetrics().clusterWorkingTime.value_or(Milliseconds{0})));
    });

    addIfNeeded("planSummary", [](auto field, auto args, auto& b) {
        if (!args.curop.getPlanSummary().empty()) {
            b.append(field, args.curop.getPlanSummary());
        }
    });

    addIfNeeded("planningTimeMicros", [](auto field, auto args, auto& b) {
        auto planningTime = args.op.getAdditiveMetrics().planningTime;
        if (planningTime) {
            b.appendNumber(field, durationCount<Microseconds>(*planningTime));
        }
    });

    addIfNeeded("estimatedCost", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.estimatedCost);
    });

    addIfNeeded("estimatedCardinality", [](auto field, auto args, auto& b) {
        OPDEBUG_APPEND_OPTIONAL(b, field, args.op.estimatedCardinality);
    });

    addIfNeeded("totalOplogSlotDurationMicros", [](auto field, auto args, auto& b) {
        if (auto totalOplogSlotDurationMicros =
                LocalOplogInfo::getOplogSlotTimeContext(args.opCtx).getTotalMicros();
            totalOplogSlotDurationMicros > Microseconds::zero()) {
            b.appendNumber(field, durationCount<Microseconds>(totalOplogSlotDurationMicros));
        }
    });

    addIfNeeded("execStats", [](auto field, auto args, auto& b) {
        if (!args.op.execStats.isEmpty()) {
            b.append(field, args.op.execStats);
        }
    });

    if (!requestedFields.empty()) {
        std::stringstream ss;
        ss << "No such field (or fields) available for profile filter";
        auto sep = ": ";
        for (auto&& s : requestedFields) {
            ss << sep << s;
            sep = ", ";
        }
        uasserted(4910200, ss.str());
    }

    return [pieces = std::move(pieces)](OpDebug::AppendArgs args) {
        BSONObjBuilder bob;
        for (const auto& piece : pieces) {
            piece(args, bob);
        }
        return bob.obj();
    };
}

void OpDebug::setPlanSummaryMetrics(PlanSummaryStats&& planSummaryStats) {
    // Data-bearing node metrics need to be aggregated here rather than just assigned.
    // Certain operations like $mergeCursors may have already accumulated metrics from remote
    // data-bearing nodes, and we need to add in the work done locally.
    AdditiveMetrics& additiveMetrics = getAdditiveMetrics();
    additiveMetrics.keysExamined =
        additiveMetrics.keysExamined.value_or(0) + planSummaryStats.totalKeysExamined;
    additiveMetrics.docsExamined =
        additiveMetrics.docsExamined.value_or(0) + planSummaryStats.totalDocsExamined;
    additiveMetrics.hasSortStage = additiveMetrics.hasSortStage || planSummaryStats.hasSortStage;
    additiveMetrics.usedDisk = additiveMetrics.usedDisk || planSummaryStats.usedDisk;
    additiveMetrics.fromMultiPlanner =
        additiveMetrics.fromMultiPlanner || planSummaryStats.fromMultiPlanner;
    // Note that fromPlanCache is an AND of all operations rather than an OR like the other metrics.
    // This is to ensure we register when any part of the query _missed_ the cache, which is thought
    // to be the more interesting event.
    if (!additiveMetrics.fromPlanCache.has_value()) {
        additiveMetrics.fromPlanCache = true;
    }
    *additiveMetrics.fromPlanCache =
        *additiveMetrics.fromPlanCache && planSummaryStats.fromPlanCache;

    spillingStatsPerStage = std::move(planSummaryStats.spillingStatsPerStage);

    sortTotalDataSizeBytes = planSummaryStats.sortTotalDataSizeBytes;
    keysSorted = planSummaryStats.keysSorted;
    collectionScans = planSummaryStats.collectionScans;
    collectionScansNonTailable = planSummaryStats.collectionScansNonTailable;

    replanReason = std::move(planSummaryStats.replanReason);
    indexesUsed = std::move(planSummaryStats.indexesUsed);

    if (planSummaryStats.planSelectionStrategy) {
        additiveMetrics.planSelectionStrategy = planSummaryStats.planSelectionStrategy;
    }

    usedJoinOptimization = usedJoinOptimization || planSummaryStats.usedJoinOptimization;
}

BSONObj OpDebug::makeFlowControlObject(FlowControlTicketholder::CurOp stats) {
    BSONObjBuilder builder;
    if (stats.ticketsAcquired > 0) {
        builder.append("acquireCount", stats.ticketsAcquired);
    }

    if (stats.acquireWaitCount > 0) {
        builder.append("acquireWaitCount", stats.acquireWaitCount);
    }

    if (stats.timeAcquiringMicros > 0) {
        builder.append("timeAcquiringMicros", stats.timeAcquiringMicros);
    }

    return builder.obj();
}

BSONObj OpDebug::makeMongotDebugStatsObject() const {
    BSONObjBuilder cursorBuilder;
    invariant(mongotCursorId);
    cursorBuilder.append("cursorid", mongotCursorId.value());
    if (msWaitingForMongot) {
        cursorBuilder.append("timeWaitingMillis", msWaitingForMongot.value());
    }
    cursorBuilder.append("batchNum", mongotBatchNum);
    if (!mongotCountVal.isEmpty()) {
        cursorBuilder.append("resultCount", mongotCountVal);
    }
    if (!mongotSlowQueryLog.isEmpty()) {
        cursorBuilder.appendElements(mongotSlowQueryLog);
    }
    return cursorBuilder.obj();
}

void OpDebug::addResolvedViews(const std::vector<NamespaceString>& namespaces,
                               const std::vector<BSONObj>& pipeline) {
    if (namespaces.empty())
        return;

    if (resolvedViews.find(namespaces.front()) == resolvedViews.end()) {
        resolvedViews[namespaces.front()] = std::make_pair(namespaces, pipeline);
    }
}

static void appendResolvedViewsInfoImpl(
    BSONArrayBuilder& resolvedViewsArr,
    const std::map<NamespaceString, std::pair<std::vector<NamespaceString>, std::vector<BSONObj>>>&
        resolvedViews) {
    for (const auto& kv : resolvedViews) {
        const NamespaceString& viewNss = kv.first;
        const std::vector<NamespaceString>& dependencies = kv.second.first;
        const std::vector<BSONObj>& pipeline = kv.second.second;

        BSONObjBuilder aView;
        aView.append("viewNamespace",
                     NamespaceStringUtil::serialize(viewNss, SerializationContext::stateDefault()));

        BSONArrayBuilder dependenciesArr(aView.subarrayStart("dependencyChain"));
        for (const auto& nss : dependencies) {
            dependenciesArr.append(std::string{nss.coll()});
        }
        dependenciesArr.doneFast();

        BSONArrayBuilder pipelineArr(aView.subarrayStart("resolvedPipeline"));
        for (const auto& stage : pipeline) {
            pipelineArr.append(stage);
        }
        pipelineArr.doneFast();

        resolvedViewsArr.append(redact(aView.done()));
    }
}

void OpDebug::addCursorStageReturned(size_t cursorStageReturned) {
    AdditiveMetrics& additiveMetrics = getAdditiveMetrics();
    additiveMetrics.cursorStageReturned =
        additiveMetrics.cursorStageReturned.value_or(0) + cursorStageReturned;
}

CursorMetrics OpDebug::getCursorMetrics(size_t opIndex) const {
    CursorMetrics metrics;

    const AdditiveMetrics& additiveMetrics = getAdditiveMetrics(opIndex);
    metrics.setKeysExamined(additiveMetrics.keysExamined.value_or(0));
    metrics.setDocsExamined(additiveMetrics.docsExamined.value_or(0));
    if (additiveMetrics.cursorStageReturned) {
        metrics.setCursorStageReturned(*additiveMetrics.cursorStageReturned);
    }
    metrics.setBytesRead(additiveMetrics.bytesRead.value_or(0));

    metrics.setReadingTimeMicros(additiveMetrics.readingTime.value_or(Microseconds(0)).count());
    metrics.setWorkingTimeMillis(
        additiveMetrics.clusterWorkingTime.value_or(Milliseconds(0)).count());
    metrics.setCpuNanos(additiveMetrics.cpuNanos.value_or(Nanoseconds(0)).count());

    metrics.setDelinquentAcquisitions(additiveMetrics.delinquentAcquisitions.value_or(0));
    metrics.setTotalAcquisitionDelinquencyMillis(
        additiveMetrics.totalAcquisitionDelinquency.value_or(Milliseconds(0)).count());
    metrics.setMaxAcquisitionDelinquencyMillis(
        additiveMetrics.maxAcquisitionDelinquency.value_or(Milliseconds(0)).count());

    metrics.setTotalTimeQueuedMicros(
        additiveMetrics.totalTimeQueuedMicros.value_or(Microseconds(0)).count());
    metrics.setTotalAdmissions(additiveMetrics.totalAdmissions.value_or(0));
    metrics.setWasLoadShed(additiveMetrics.wasLoadShed.value_or(false));
    metrics.setWasDeprioritized(additiveMetrics.wasDeprioritized.value_or(false));
    metrics.setWasMarkedNonDeprioritizable(
        additiveMetrics.wasMarkedNonDeprioritizable.value_or(false));

    metrics.setNumInterruptChecks(additiveMetrics.numInterruptChecks.value_or(0));
    metrics.setOverdueInterruptApproxMaxMillis(
        additiveMetrics.overdueInterruptApproxMax.value_or(Milliseconds(0)).count());
    if (additiveMetrics.cpuTimeAtMaxInterruptDelinquency) {
        metrics.setCpuTimeAtMaxInterruptDelinquencyMicros(
            durationCount<Microseconds>(*additiveMetrics.cpuTimeAtMaxInterruptDelinquency));
    }

    metrics.setHasSortStage(additiveMetrics.hasSortStage);
    metrics.setUsedDisk(additiveMetrics.usedDisk);
    metrics.setFromMultiPlanner(additiveMetrics.fromMultiPlanner);
    metrics.setFromPlanCache(additiveMetrics.fromPlanCache.value_or(false));

    metrics.setNMatched(additiveMetrics.nMatched.value_or(0));
    metrics.setNModified(additiveMetrics.nModified.value_or(0));
    metrics.setNInserted(additiveMetrics.ninserted.value_or(0));
    metrics.setNDeleted(additiveMetrics.ndeleted.value_or(0));
    metrics.setNUpserted(additiveMetrics.nUpserted.value_or(0));
    metrics.setKeysInserted(additiveMetrics.keysInserted.value_or(0));
    metrics.setKeysDeleted(additiveMetrics.keysDeleted.value_or(0));

    metrics.setPlanningTimeMicros(additiveMetrics.planningTime.value_or(Microseconds(0)).count());
    if (additiveMetrics.planSelectionStrategy) {
        metrics.setPlanSelectionStrategy(
            std::string{getPlanSelectionStrategyName(*additiveMetrics.planSelectionStrategy)});
    }

    // Only set non-zero CE method counts for sparser wire protocol.
    CardinalityEstimationMethods ceMethods;
    if (auto val = additiveMetrics.cardinalityEstimationMethods.getHistogram(); val && *val > 0) {
        ceMethods.setHistogram(*val);
    }
    if (auto val = additiveMetrics.cardinalityEstimationMethods.getSampling(); val && *val > 0) {
        ceMethods.setSampling(*val);
    }
    if (auto val = additiveMetrics.cardinalityEstimationMethods.getHeuristics(); val && *val > 0) {
        ceMethods.setHeuristics(*val);
    }
    if (auto val = additiveMetrics.cardinalityEstimationMethods.getMixed(); val && *val > 0) {
        ceMethods.setMixed(*val);
    }
    if (auto val = additiveMetrics.cardinalityEstimationMethods.getMetadata(); val && *val > 0) {
        ceMethods.setMetadata(*val);
    }
    if (auto val = additiveMetrics.cardinalityEstimationMethods.getCode(); val && *val > 0) {
        ceMethods.setCode(*val);
    }
    if (auto val = additiveMetrics.cardinalityEstimationMethods.getHyperLogLog(); val && *val > 0) {
        ceMethods.setHyperLogLog(*val);
    }
    if (auto val = additiveMetrics.cardinalityEstimationMethods.getMcvNdv(); val && *val > 0) {
        ceMethods.setMcvNdv(*val);
    }
    metrics.setCardinalityEstimationMethods(ceMethods);

    metrics.setNDocsSampled(additiveMetrics.nDocsSampled.value_or(0));

    if (!additiveMetrics.planShapeCounts.empty()) {
        metrics.setPlanShapeCounts(additiveMetrics.planShapeCounts);
    }
    // Only report clusterPeakTrackedMemBytes on the final response so the router won't double count
    // remote shard peaks.
    bool isFinalResponse = cursorExhausted || cursorid == -1;
    metrics.setClusterPeakTrackedMemBytes(isFinalResponse
                                              ? additiveMetrics.clusterPeakTrackedMemBytes.value_or(
                                                    additiveMetrics.peakTrackedMemBytes.value_or(0))
                                              : 0);
    return metrics;
}

boost::optional<query_shape::QueryShapeHash> OpDebug::getQueryShapeHash() const {
    // Access to OpDebug is already synchronized, therefore no extra lock is taken here.
    return _queryShapeHash;
}

void OpDebug::setQueryShapeHash(OperationContext* opCtx,
                                const boost::optional<query_shape::QueryShapeHash>& hash) {
    std::lock_guard<Client> lk(*opCtx->getClient());
    _queryShapeHash = hash;
    _didComputeQueryShapeHash = true;
}

const query_settings::QuerySettings& OpDebug::getQuerySettings() const {
    return _querySettings;
}

void OpDebug::setQuerySettings(OperationContext* opCtx, query_settings::QuerySettings settings) {
    std::lock_guard<Client> lk(*opCtx->getClient());
    _querySettings = std::move(settings);
}

BSONArray OpDebug::getResolvedViewsInfo() const {
    BSONArrayBuilder resolvedViewsArr;
    appendResolvedViewsInfoImpl(resolvedViewsArr, this->resolvedViews);
    return resolvedViewsArr.arr();
}

void OpDebug::appendResolvedViewsInfo(BSONObjBuilder& builder) const {
    BSONArrayBuilder resolvedViewsArr(builder.subarrayStart("resolvedViews"));
    appendResolvedViewsInfoImpl(resolvedViewsArr, this->resolvedViews);
    resolvedViewsArr.doneFast();
}

std::string OpDebug::getCollectionTypeFromNamespaceString(const NamespaceString& nss) const {
    if (nss.isEmpty()) {
        return "none";
    }

    // Use the stored collectionType field when it unambiguously identifies the type.
    if (auto ct = collectionType; ct && *ct == query_shape::CollectionType::kView) {
        return "view";
    }

    // TODO SERVER-122866 Remove this block and use 'collectionType' value for both views and
    // timeseries. We can't do this currently because 'collectionType' is incorrectly reported as
    // "timeseries" for queries on a view over a timeseries collection.
    if (!resolvedViews.empty()) {
        auto dependencyItr = resolvedViews.find(nss);
        // 'resolvedViews' might be populated if any other collection as a part of the query is on a
        // view. However, it will not have associated dependencies.
        if (dependencyItr != resolvedViews.end()) {
            const std::vector<NamespaceString>& dependencies = dependencyItr->second.first;

            auto nssIterInDeps = std::find(dependencies.begin(), dependencies.end(), nss);
            tassert(7589000,
                    str::stream() << "The view with ns: " << nss.toStringForErrorMsg()
                                  << ", should have a valid dependency.",
                    nssIterInDeps != (dependencies.end() - 1) &&
                        nssIterInDeps != dependencies.end());

            // The underlying namespace for the view/timeseries collection is the next namespace in
            // the dependency chain. If the view depends on a timeseries buckets collection, then it
            // is a timeseries collection, otherwise it is a regular view.
            const NamespaceString& underlyingNss = *std::next(nssIterInDeps);
            if (underlyingNss.isTimeseriesBucketsCollection()) {
                return "timeseries";
            }
            return "view";
        }
    }

    if (nss.isTimeseriesBucketsCollection()) {
        return "timeseriesBuckets";
    } else if (nss.isSystem()) {
        return "system";
    } else if (nss.isConfigDB()) {
        return "config";
    } else if (nss.isAdminDB()) {
        return "admin";
    } else if (nss.isLocalDB()) {
        return "local";
    } else if (nss.isNormalCollection()) {
        return "normal";
    }
    return "unknown";
}

namespace {

/**
 * Adds two boost::optionals of the same type with an operator+() together. Returns boost::none if
 * both 'lhs' and 'rhs' are uninitialized, or the sum of 'lhs' and 'rhs' if they are both
 * initialized. Returns 'lhs' if only 'rhs' is uninitialized and vice-versa.
 */
template <typename T>
boost::optional<T> addOptionals(const boost::optional<T>& lhs, const boost::optional<T>& rhs) {
    if (!rhs) {
        return lhs;
    }
    return lhs ? (*lhs + *rhs) : rhs;
}

/**
 * Takes the maximum of two optionals, treating uninitialized values as absent (not zero). Returns
 * boost::none if both are uninitialized. Returns 'lhs' if only 'rhs' is uninitialized and
 * vice-versa.
 */
template <typename T>
boost::optional<T> maxOptionals(const boost::optional<T>& lhs, const boost::optional<T>& rhs) {
    if (!rhs) {
        return lhs;
    }
    return lhs ? boost::optional<T>(std::max(*lhs, *rhs)) : rhs;
}
}  // namespace

void OpDebug::AdditiveMetrics::add(const AdditiveMetrics& otherMetrics) {
    keysExamined = addOptionals(keysExamined, otherMetrics.keysExamined);
    docsExamined = addOptionals(docsExamined, otherMetrics.docsExamined);
    cursorStageReturned = addOptionals(cursorStageReturned, otherMetrics.cursorStageReturned);
    bytesRead = addOptionals(bytesRead, otherMetrics.bytesRead);
    nMatched = addOptionals(nMatched, otherMetrics.nMatched);
    nreturned = addOptionals(nreturned, otherMetrics.nreturned);
    nBatches = addOptionals(nBatches, otherMetrics.nBatches);
    nModified = addOptionals(nModified, otherMetrics.nModified);
    ninserted = addOptionals(ninserted, otherMetrics.ninserted);
    ndeleted = addOptionals(ndeleted, otherMetrics.ndeleted);
    nUpserted = addOptionals(nUpserted, otherMetrics.nUpserted);
    nUpdateOps = nUpdateOps.has_value() ? nUpdateOps : otherMetrics.nUpdateOps;
    nDeleteOps = nDeleteOps.has_value() ? nDeleteOps : otherMetrics.nDeleteOps;
    nInsertOps = nInsertOps.has_value() ? nInsertOps : otherMetrics.nInsertOps;
    keysInserted = addOptionals(keysInserted, otherMetrics.keysInserted);
    keysDeleted = addOptionals(keysDeleted, otherMetrics.keysDeleted);
    readingTime = addOptionals(readingTime, otherMetrics.readingTime);
    clusterWorkingTime = addOptionals(clusterWorkingTime, otherMetrics.clusterWorkingTime);
    cpuNanos = addOptionals(cpuNanos, otherMetrics.cpuNanos);
    executionTime = addOptionals(executionTime, otherMetrics.executionTime);

    numInterruptChecks = addOptionals(numInterruptChecks, otherMetrics.numInterruptChecks);
    if (otherMetrics.overdueInterruptApproxMax.has_value()) {
        if (!overdueInterruptApproxMax ||
            query_stats::shouldReplaceInterruptDelinquency(
                overdueInterruptApproxMax.value_or(Milliseconds{0}),
                cpuTimeAtMaxInterruptDelinquency,
                *otherMetrics.overdueInterruptApproxMax,
                otherMetrics.cpuTimeAtMaxInterruptDelinquency)) {
            overdueInterruptApproxMax = otherMetrics.overdueInterruptApproxMax;
            cpuTimeAtMaxInterruptDelinquency = otherMetrics.cpuTimeAtMaxInterruptDelinquency;
        }
    }

    delinquentAcquisitions =
        addOptionals(delinquentAcquisitions, otherMetrics.delinquentAcquisitions);
    totalAcquisitionDelinquency =
        addOptionals(totalAcquisitionDelinquency, otherMetrics.totalAcquisitionDelinquency);
    if (otherMetrics.maxAcquisitionDelinquency.has_value()) {
        maxAcquisitionDelinquency = std::max(maxAcquisitionDelinquency.value_or(Milliseconds(0)),
                                             *otherMetrics.maxAcquisitionDelinquency);
    }
    totalTimeQueuedMicros = addOptionals(totalTimeQueuedMicros, otherMetrics.totalTimeQueuedMicros);
    totalAdmissions = addOptionals(totalAdmissions, otherMetrics.totalAdmissions);
    totalNormalPriorityAdmissions =
        addOptionals(totalNormalPriorityAdmissions, otherMetrics.totalNormalPriorityAdmissions);
    totalLowPriorityAdmissions =
        addOptionals(totalLowPriorityAdmissions, otherMetrics.totalLowPriorityAdmissions);
    wasLoadShed = addOptionals(wasLoadShed, otherMetrics.wasLoadShed);
    wasDeprioritized = addOptionals(wasDeprioritized, otherMetrics.wasDeprioritized);
    wasMarkedNonDeprioritizable =
        addOptionals(wasMarkedNonDeprioritizable, otherMetrics.wasMarkedNonDeprioritizable);

    hasSortStage = hasSortStage || otherMetrics.hasSortStage;
    usedDisk = usedDisk || otherMetrics.usedDisk;
    fromMultiPlanner = fromMultiPlanner || otherMetrics.fromMultiPlanner;
    // Note that fromPlanCache is an AND of all operations rather than an OR like the other metrics.
    // This is to ensure we register when any part of the query _missed_ the cache, which is thought
    // to be the more interesting event.
    if (!fromPlanCache.has_value()) {
        fromPlanCache = true;
    }
    *fromPlanCache = *fromPlanCache && otherMetrics.fromPlanCache.value_or(true);

    planningTime = addOptionals(planningTime, otherMetrics.planningTime);

    cardinalityEstimationMethods.setHistogram(
        cardinalityEstimationMethods.getHistogram().value_or(0) +
        otherMetrics.cardinalityEstimationMethods.getHistogram().value_or(0));
    cardinalityEstimationMethods.setSampling(
        cardinalityEstimationMethods.getSampling().value_or(0) +
        otherMetrics.cardinalityEstimationMethods.getSampling().value_or(0));
    cardinalityEstimationMethods.setHeuristics(
        cardinalityEstimationMethods.getHeuristics().value_or(0) +
        otherMetrics.cardinalityEstimationMethods.getHeuristics().value_or(0));
    cardinalityEstimationMethods.setMixed(
        cardinalityEstimationMethods.getMixed().value_or(0) +
        otherMetrics.cardinalityEstimationMethods.getMixed().value_or(0));
    cardinalityEstimationMethods.setMetadata(
        cardinalityEstimationMethods.getMetadata().value_or(0) +
        otherMetrics.cardinalityEstimationMethods.getMetadata().value_or(0));
    cardinalityEstimationMethods.setCode(
        cardinalityEstimationMethods.getCode().value_or(0) +
        otherMetrics.cardinalityEstimationMethods.getCode().value_or(0));
    cardinalityEstimationMethods.setHyperLogLog(
        cardinalityEstimationMethods.getHyperLogLog().value_or(0) +
        otherMetrics.cardinalityEstimationMethods.getHyperLogLog().value_or(0));
    cardinalityEstimationMethods.setMcvNdv(
        cardinalityEstimationMethods.getMcvNdv().value_or(0) +
        otherMetrics.cardinalityEstimationMethods.getMcvNdv().value_or(0));
    nDocsSampled = addOptionals(nDocsSampled, otherMetrics.nDocsSampled);
    // The strategy describes the query's plan, not the batch, so any value observed by any batch
    // belongs to the query. getMores re-report the plan the originating command selected, and an
    // operation that did not plan at all reports none and leaves the recorded value in place.
    if (otherMetrics.planSelectionStrategy) {
        planSelectionStrategy = otherMetrics.planSelectionStrategy;
    }
    peakTrackedMemBytes = maxOptionals(peakTrackedMemBytes, otherMetrics.peakTrackedMemBytes);
    clusterPeakTrackedMemBytes =
        maxOptionals(clusterPeakTrackedMemBytes, otherMetrics.clusterPeakTrackedMemBytes);
    planShapeCounts.add(otherMetrics.planShapeCounts);
}

void OpDebug::AdditiveMetrics::aggregateDataBearingNodeMetrics(
    const query_stats::DataBearingNodeMetrics& metrics) {
    keysExamined = keysExamined.value_or(0) + metrics.keysExamined;
    docsExamined = docsExamined.value_or(0) + metrics.docsExamined;
    if (metrics.cursorStageReturned) {
        cursorStageReturned = cursorStageReturned.value_or(0) + *metrics.cursorStageReturned;
    }
    bytesRead = bytesRead.value_or(0) + metrics.bytesRead;
    readingTime = readingTime.value_or(Microseconds(0)) + metrics.readingTime;
    clusterWorkingTime = clusterWorkingTime.value_or(Milliseconds(0)) + metrics.clusterWorkingTime;
    cpuNanos = cpuNanos.value_or(Nanoseconds(0)) + metrics.cpuNanos;
    nMatched = nMatched.value_or(0) + metrics.nMatched;
    nModified = nModified.value_or(0) + metrics.nModified;
    ninserted = ninserted.value_or(0) + metrics.nInserted;
    ndeleted = ndeleted.value_or(0) + metrics.nDeleted;
    nUpserted = nUpserted.value_or(0) + metrics.nUpserted;
    keysInserted = keysInserted.value_or(0) + metrics.keysInserted;
    keysDeleted = keysDeleted.value_or(0) + metrics.keysDeleted;

    delinquentAcquisitions = delinquentAcquisitions.value_or(0) + metrics.delinquentAcquisitions;
    totalAcquisitionDelinquency =
        totalAcquisitionDelinquency.value_or(Milliseconds(0)) + metrics.totalAcquisitionDelinquency;
    maxAcquisitionDelinquency = std::max(maxAcquisitionDelinquency.value_or(Milliseconds(0)),
                                         metrics.maxAcquisitionDelinquency);

    totalTimeQueuedMicros =
        totalTimeQueuedMicros.value_or(Microseconds(0)) + metrics.totalTimeQueuedMicros;
    totalAdmissions = totalAdmissions.value_or(0) + metrics.totalAdmissions;
    totalNormalPriorityAdmissions =
        totalNormalPriorityAdmissions.value_or(0) + metrics.totalNormalPriorityAdmissions;
    totalLowPriorityAdmissions =
        totalLowPriorityAdmissions.value_or(0) + metrics.totalLowPriorityAdmissions;
    wasLoadShed = wasLoadShed.value_or(false) || metrics.wasLoadShed;
    wasDeprioritized = wasDeprioritized.value_or(false) || metrics.wasDeprioritized;
    wasMarkedNonDeprioritizable =
        wasMarkedNonDeprioritizable.value_or(false) || metrics.wasMarkedNonDeprioritizable;

    numInterruptChecks = numInterruptChecks.value_or(0) + metrics.numInterruptChecks;
    if (!overdueInterruptApproxMax ||
        query_stats::shouldReplaceInterruptDelinquency(
            overdueInterruptApproxMax.value_or(Milliseconds{0}),
            cpuTimeAtMaxInterruptDelinquency,
            metrics.overdueInterruptApproxMax,
            metrics.cpuTimeAtMaxInterruptDelinquency)) {
        overdueInterruptApproxMax = metrics.overdueInterruptApproxMax;
        cpuTimeAtMaxInterruptDelinquency = metrics.cpuTimeAtMaxInterruptDelinquency;
    }

    hasSortStage = hasSortStage || metrics.hasSortStage;
    usedDisk = usedDisk || metrics.usedDisk;
    fromMultiPlanner = fromMultiPlanner || metrics.fromMultiPlanner;
    // Note that fromPlanCache is an AND of all operations rather than an OR like the other metrics.
    // This is to ensure we register when any part of the query _missed_ the cache, which is thought
    // to be the more interesting event.
    if (!fromPlanCache.has_value()) {
        fromPlanCache = true;
    }
    *fromPlanCache = *fromPlanCache && metrics.fromPlanCache;

    planningTime = planningTime.value_or(Microseconds(0)) + metrics.planningTime;

    cardinalityEstimationMethods.setHistogram(
        cardinalityEstimationMethods.getHistogram().value_or(0) +
        metrics.cardinalityEstimationMethods.getHistogram().value_or(0));
    cardinalityEstimationMethods.setSampling(
        cardinalityEstimationMethods.getSampling().value_or(0) +
        metrics.cardinalityEstimationMethods.getSampling().value_or(0));
    cardinalityEstimationMethods.setHeuristics(
        cardinalityEstimationMethods.getHeuristics().value_or(0) +
        metrics.cardinalityEstimationMethods.getHeuristics().value_or(0));
    cardinalityEstimationMethods.setMixed(
        cardinalityEstimationMethods.getMixed().value_or(0) +
        metrics.cardinalityEstimationMethods.getMixed().value_or(0));
    cardinalityEstimationMethods.setMetadata(
        cardinalityEstimationMethods.getMetadata().value_or(0) +
        metrics.cardinalityEstimationMethods.getMetadata().value_or(0));
    cardinalityEstimationMethods.setCode(
        cardinalityEstimationMethods.getCode().value_or(0) +
        metrics.cardinalityEstimationMethods.getCode().value_or(0));
    cardinalityEstimationMethods.setHyperLogLog(
        cardinalityEstimationMethods.getHyperLogLog().value_or(0) +
        metrics.cardinalityEstimationMethods.getHyperLogLog().value_or(0));
    cardinalityEstimationMethods.setMcvNdv(
        cardinalityEstimationMethods.getMcvNdv().value_or(0) +
        metrics.cardinalityEstimationMethods.getMcvNdv().value_or(0));
    nDocsSampled = nDocsSampled.value_or(0) + metrics.nDocsSampled;
    planShapeCounts.add(metrics.planShapeCounts);
    if (metrics.planSelectionStrategy) {
        // Each shard plans its own copy of a sharded query, so a query that spans shards with
        // different strategies keeps the last one aggregated. That is an approximation of the
        // query's ranker, not a correctness invariant; see DataBearingNodeMetrics.
        planSelectionStrategy = metrics.planSelectionStrategy;
    }
    clusterPeakTrackedMemBytes =
        clusterPeakTrackedMemBytes.value_or(0) + metrics.clusterPeakTrackedMemBytes;
}

void OpDebug::AdditiveMetrics::aggregateDataBearingNodeMetrics(
    const boost::optional<query_stats::DataBearingNodeMetrics>& metrics) {
    if (metrics) {
        aggregateDataBearingNodeMetrics(*metrics);
    }
}

void OpDebug::AdditiveMetrics::aggregateCursorMetrics(const CursorMetrics& metrics) {
    // 'planSelectionStrategy' travels as a name so a shard running a newer version can add a
    // strategy without the router having to know it; an unknown name is simply not attributed.
    boost::optional<PlanSelectionStrategy> planSelectionStrategy;
    if (const auto& strategyName = metrics.getPlanSelectionStrategy(); strategyName) {
        planSelectionStrategy = parsePlanSelectionStrategy(*strategyName);
    }

    aggregateDataBearingNodeMetrics(query_stats::DataBearingNodeMetrics{
        .keysExamined = static_cast<uint64_t>(metrics.getKeysExamined()),
        .docsExamined = static_cast<uint64_t>(metrics.getDocsExamined()),
        .cursorStageReturned = metrics.getCursorStageReturned().map(
            [](long long value) { return static_cast<uint64_t>(value); }),
        .bytesRead = static_cast<uint64_t>(metrics.getBytesRead()),
        .readingTime = Microseconds(metrics.getReadingTimeMicros()),
        .clusterWorkingTime = Milliseconds(metrics.getWorkingTimeMillis()),
        .cpuNanos = Nanoseconds(metrics.getCpuNanos()),
        .delinquentAcquisitions = static_cast<uint64_t>(metrics.getDelinquentAcquisitions()),
        .totalAcquisitionDelinquency = Milliseconds(metrics.getTotalAcquisitionDelinquencyMillis()),
        .maxAcquisitionDelinquency = Milliseconds(metrics.getMaxAcquisitionDelinquencyMillis()),
        .numInterruptChecks = static_cast<uint64_t>(metrics.getNumInterruptChecks()),
        .overdueInterruptApproxMax = Milliseconds(metrics.getOverdueInterruptApproxMaxMillis()),
        .cpuTimeAtMaxInterruptDelinquency =
            query_stats::map(metrics.getCpuTimeAtMaxInterruptDelinquencyMicros(),
                             &query_stats::coerce<Microseconds>),
        .hasSortStage = metrics.getHasSortStage(),
        .usedDisk = metrics.getUsedDisk(),
        .fromMultiPlanner = metrics.getFromMultiPlanner(),
        .fromPlanCache = metrics.getFromPlanCache(),
        .nMatched = static_cast<uint64_t>(metrics.getNMatched()),
        .nUpserted = static_cast<uint64_t>(metrics.getNUpserted()),
        .nModified = static_cast<uint64_t>(metrics.getNModified()),
        .nDeleted = static_cast<uint64_t>(metrics.getNDeleted()),
        .nInserted = static_cast<uint64_t>(metrics.getNInserted()),
        .keysInserted = static_cast<uint64_t>(metrics.getKeysInserted()),
        .keysDeleted = static_cast<uint64_t>(metrics.getKeysDeleted()),
        .totalTimeQueuedMicros = Microseconds(metrics.getTotalTimeQueuedMicros()),
        .totalAdmissions = static_cast<uint64_t>(metrics.getTotalAdmissions()),
        .totalNormalPriorityAdmissions =
            static_cast<uint64_t>(metrics.getTotalNormalPriorityAdmissions()),
        .totalLowPriorityAdmissions =
            static_cast<uint64_t>(metrics.getTotalLowPriorityAdmissions()),
        .wasLoadShed = metrics.getWasLoadShed(),
        .wasDeprioritized = metrics.getWasDeprioritized(),
        .wasMarkedNonDeprioritizable = metrics.getWasMarkedNonDeprioritizable(),
        .planningTime = Microseconds(metrics.getPlanningTimeMicros()),
        .cardinalityEstimationMethods = metrics.getCardinalityEstimationMethods(),
        .nDocsSampled = static_cast<uint64_t>(metrics.getNDocsSampled()),
        .planShapeCounts =
            metrics.getPlanShapeCounts().value_or(plan_shape_counters::PlanShapeCounts{}),
        .planSelectionStrategy = planSelectionStrategy,
        .clusterPeakTrackedMemBytes =
            static_cast<uint64_t>(metrics.getClusterPeakTrackedMemBytes())});
}

void OpDebug::AdditiveMetrics::aggregateStorageStats(const StorageStats& stats) {
    bytesRead = bytesRead.value_or(0) + stats.bytesRead();
    readingTime = readingTime.value_or(Microseconds(0)) + stats.readingTime();
}

// TODO SERVER-130797 investigate if all metrics need to be reset in AdditiveMetrics::reset
void OpDebug::AdditiveMetrics::reset() {
    overdueInterruptApproxMax = boost::none;
    cpuTimeAtMaxInterruptDelinquency = boost::none;
    keysExamined = boost::none;
    docsExamined = boost::none;
    cursorStageReturned = boost::none;
    nMatched = boost::none;
    nreturned = boost::none;
    nBatches = boost::none;
    nModified = boost::none;
    ninserted = boost::none;
    ndeleted = boost::none;
    nUpserted = boost::none;
    keysInserted = boost::none;
    keysDeleted = boost::none;
    executionTime = boost::none;
    nUpdateOps = boost::none;
    nDeleteOps = boost::none;
    nInsertOps = boost::none;
    peakTrackedMemBytes = boost::none;
    clusterPeakTrackedMemBytes = boost::none;
    planShapeCounts = {};
}

// TODO SERVER-130797 investigate if all metrics need to be compared in AdditiveMetrics::equals
bool OpDebug::AdditiveMetrics::equals(const AdditiveMetrics& otherMetrics) const {
    return keysExamined == otherMetrics.keysExamined && docsExamined == otherMetrics.docsExamined &&
        cursorStageReturned == otherMetrics.cursorStageReturned &&
        nMatched == otherMetrics.nMatched && nreturned == otherMetrics.nreturned &&
        nBatches == otherMetrics.nBatches && nModified == otherMetrics.nModified &&
        ninserted == otherMetrics.ninserted && ndeleted == otherMetrics.ndeleted &&
        nUpserted == otherMetrics.nUpserted && keysInserted == otherMetrics.keysInserted &&
        keysDeleted == otherMetrics.keysDeleted && executionTime == otherMetrics.executionTime &&
        nUpdateOps == otherMetrics.nUpdateOps && nDeleteOps == otherMetrics.nDeleteOps &&
        nInsertOps == otherMetrics.nInsertOps;
}

void OpDebug::AdditiveMetrics::incrementKeysInserted(long long n) {
    if (!keysInserted) {
        keysInserted = 0;
    }
    *keysInserted += n;
}

void OpDebug::AdditiveMetrics::incrementKeysDeleted(long long n) {
    if (!keysDeleted) {
        keysDeleted = 0;
    }
    *keysDeleted += n;
}

void OpDebug::AdditiveMetrics::incrementNreturned(long long n) {
    if (!nreturned) {
        nreturned = 0;
    }
    *nreturned += n;
}

void OpDebug::AdditiveMetrics::incrementNBatches() {
    if (!nBatches) {
        nBatches = 0;
    }
    ++(*nBatches);
}

void OpDebug::AdditiveMetrics::incrementNinserted(long long n) {
    if (!ninserted) {
        ninserted = 0;
    }
    *ninserted += n;
}

void OpDebug::AdditiveMetrics::incrementNdeleted(long long n) {
    if (!ndeleted) {
        ndeleted = 0;
    }
    *ndeleted += n;
}

void OpDebug::AdditiveMetrics::incrementNUpserted(long long n) {
    if (!nUpserted) {
        nUpserted = 0;
    }
    *nUpserted += n;
}

std::string OpDebug::AdditiveMetrics::report() const {
    StringBuilder s;

    OPDEBUG_TOSTRING_HELP_OPTIONAL("keysExamined", keysExamined);
    OPDEBUG_TOSTRING_HELP_OPTIONAL("docsExamined", docsExamined);
    OPDEBUG_TOSTRING_HELP_OPTIONAL("cursorStageReturned", cursorStageReturned);
    OPDEBUG_TOSTRING_HELP_OPTIONAL("nMatched", nMatched);
    OPDEBUG_TOSTRING_HELP_OPTIONAL("nreturned", nreturned);
    OPDEBUG_TOSTRING_HELP_OPTIONAL("nBatches", nBatches);
    OPDEBUG_TOSTRING_HELP_OPTIONAL("nModified", nModified);
    OPDEBUG_TOSTRING_HELP_OPTIONAL("ninserted", ninserted);
    OPDEBUG_TOSTRING_HELP_OPTIONAL("ndeleted", ndeleted);
    OPDEBUG_TOSTRING_HELP_OPTIONAL("nUpserted", nUpserted);
    OPDEBUG_TOSTRING_HELP_OPTIONAL("keysInserted", keysInserted);
    OPDEBUG_TOSTRING_HELP_OPTIONAL("keysDeleted", keysDeleted);
    if (executionTime) {
        s << " durationMillis:" << durationCount<Milliseconds>(*executionTime);
        s << " durationMicros:" << durationCount<Microseconds>(*executionTime);
    }

    return s.str();
}

void OpDebug::AdditiveMetrics::report(logv2::DynamicAttributes* pAttrs) const {
    OPDEBUG_TOATTR_HELP_OPTIONAL("keysExamined", keysExamined);
    OPDEBUG_TOATTR_HELP_OPTIONAL("docsExamined", docsExamined);
    OPDEBUG_TOATTR_HELP_OPTIONAL("cursorStageReturned", cursorStageReturned);
    OPDEBUG_TOATTR_HELP_OPTIONAL("nMatched", nMatched);
    OPDEBUG_TOATTR_HELP_OPTIONAL("nreturned", nreturned);
    OPDEBUG_TOATTR_HELP_OPTIONAL("nBatches", nBatches);
    OPDEBUG_TOATTR_HELP_OPTIONAL("nModified", nModified);
    OPDEBUG_TOATTR_HELP_OPTIONAL("ninserted", ninserted);
    OPDEBUG_TOATTR_HELP_OPTIONAL("ndeleted", ndeleted);
    OPDEBUG_TOATTR_HELP_OPTIONAL("nUpserted", nUpserted);
    OPDEBUG_TOATTR_HELP_OPTIONAL("keysInserted", keysInserted);
    OPDEBUG_TOATTR_HELP_OPTIONAL("keysDeleted", keysDeleted);
    if (executionTime) {
        pAttrs->add("durationMillis", durationCount<Milliseconds>(*executionTime));
        pAttrs->add("durationMicros", durationCount<Microseconds>(*executionTime));
    }
}

BSONObj OpDebug::AdditiveMetrics::reportBSON() const {
    BSONObjBuilder b;
    OPDEBUG_APPEND_OPTIONAL(b, "keysExamined", keysExamined);
    OPDEBUG_APPEND_OPTIONAL(b, "docsExamined", docsExamined);
    OPDEBUG_APPEND_OPTIONAL(b, "cursorStageReturned", cursorStageReturned);
    OPDEBUG_APPEND_OPTIONAL(b, "nMatched", nMatched);
    OPDEBUG_APPEND_OPTIONAL(b, "nreturned", nreturned);
    OPDEBUG_APPEND_OPTIONAL(b, "nBatches", nBatches);
    OPDEBUG_APPEND_OPTIONAL(b, "nModified", nModified);
    OPDEBUG_APPEND_OPTIONAL(b, "ninserted", ninserted);
    OPDEBUG_APPEND_OPTIONAL(b, "ndeleted", ndeleted);
    OPDEBUG_APPEND_OPTIONAL(b, "nUpserted", nUpserted);
    OPDEBUG_APPEND_OPTIONAL(b, "keysInserted", keysInserted);
    OPDEBUG_APPEND_OPTIONAL(b, "keysDeleted", keysDeleted);
    if (executionTime) {
        b.appendNumber("durationMillis", durationCount<Milliseconds>(*executionTime));
        b.appendNumber("durationMicros", durationCount<Microseconds>(*executionTime));
    }
    return b.obj();
}
}  // namespace mongo
