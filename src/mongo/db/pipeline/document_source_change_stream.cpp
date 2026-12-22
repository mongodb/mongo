// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/document_source_change_stream.h"

#include "mongo/db/auth/action_set.h"
#include "mongo/db/auth/action_type.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/auth/resource_pattern.h"
#include "mongo/db/change_stream_metrics_util.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/curop.h"
#include "mongo/db/database_name.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/pipeline/change_stream.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/change_stream_pipeline_helpers.h"
#include "mongo/db/pipeline/change_stream_read_mode.h"
#include "mongo/db/pipeline/change_stream_reader_builder.h"
#include "mongo/db/pipeline/data_to_shards_allocation_query_service.h"
#include "mongo/db/pipeline/end_of_transaction_rebuild_state.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/query/allowed_contexts.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/db/topology/vector_clock/vector_clock.h"
#include "mongo/db/version_context.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_counter.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/pcre_util.h"

#include <string>
#include <string_view>

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {
using namespace std::literals::string_view_literals;

using boost::intrusive_ptr;

MONGO_FAIL_POINT_DEFINE(allowClientBackfillingStartAtOperationTime);

namespace {

otel::metrics::Counter<int64_t>& makeCsCounter(otel::metrics::MetricName name,
                                               std::string dottedPath,
                                               std::string desc) {
    otel::metrics::CounterOptions opts{};
    opts.serverStatusOptions = otel::metrics::ServerStatusOptions{
        .dottedPath = std::move(dottedPath),
        .role = ClusterRole{ClusterRole::None},
    };
    return otel::metrics::MetricsService::instance().createInt64Counter(
        name, std::move(desc), otel::metrics::MetricUnit::kEvents, opts);
}

// Renamed from "changeStreams.showExpandedEvents"; see downstream DWH/TOOLS ticket.
auto& csOptShowExpandedEvents =
    makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionShowExpandedEvents,
                  "changeStreams.option.showExpandedEvents",
                  "Number of change streams opened with showExpandedEvents.");
auto& csOptShowMigrationEvents =
    makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionShowMigrationEvents,
                  "changeStreams.option.showMigrationEvents",
                  "Number of change streams opened with showMigrationEvents.");
auto& csOptShowSystemEvents =
    makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionShowSystemEvents,
                  "changeStreams.option.showSystemEvents",
                  "Number of change streams opened with showSystemEvents.");
auto& csOptShowRawUpdateDescription =
    makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionShowRawUpdateDescription,
                  "changeStreams.option.showRawUpdateDescription",
                  "Number of change streams opened with showRawUpdateDescription.");
auto& csOptIgnoreRemovedShards =
    makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionIgnoreRemovedShards,
                  "changeStreams.option.ignoreRemovedShards",
                  "Number of change streams opened with ignoreRemovedShards.");
auto& csOptShowEndOfTransactionWhenAvailable =
    makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionShowEndOfTransactionWhenAvailable,
                  "changeStreams.option.showEndOfTransaction.whenAvailable",
                  "Number of change streams opened with showEndOfTransaction=whenAvailable.");
auto& csOptShowEndOfTransactionRequired =
    makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionShowEndOfTransactionRequired,
                  "changeStreams.option.showEndOfTransaction.required",
                  "Number of change streams opened with showEndOfTransaction=required.");
auto& csOptMatchCollectionUUIDForUpdateLookup =
    makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionMatchCollectionUUIDForUpdateLookup,
                  "changeStreams.option.matchCollectionUUIDForUpdateLookup",
                  "Number of change streams opened with matchCollectionUUIDForUpdateLookup.");
auto& csOptStartAfter = makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionStartAfter,
                                      "changeStreams.option.startAfter",
                                      "Number of change streams opened with startAfter.");
auto& csOptResumeAfter = makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionResumeAfter,
                                       "changeStreams.option.resumeAfter",
                                       "Number of change streams opened with resumeAfter.");
auto& csOptStartAtOperationTime =
    makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionStartAtOperationTime,
                  "changeStreams.option.startAtOperationTime",
                  "Number of change streams opened with startAtOperationTime.");
auto& csOptFullDocumentRequired =
    makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionFullDocumentRequired,
                  "changeStreams.option.fullDocument.required",
                  "Number of change streams opened with fullDocument=required.");
auto& csOptFullDocumentUpdateLookup =
    makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionFullDocumentUpdateLookup,
                  "changeStreams.option.fullDocument.updateLookup",
                  "Number of change streams opened with fullDocument=updateLookup.");
auto& csOptFullDocumentWhenAvailable =
    makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionFullDocumentWhenAvailable,
                  "changeStreams.option.fullDocument.whenAvailable",
                  "Number of change streams opened with fullDocument=whenAvailable.");
auto& csOptFullDocumentBeforeChangeRequired =
    makeCsCounter(otel::metrics::MetricNames::kChangeStreamOptionFullDocumentBeforeChangeRequired,
                  "changeStreams.option.fullDocumentBeforeChange.required",
                  "Number of change streams opened with fullDocumentBeforeChange=required.");
auto& csOptFullDocumentBeforeChangeWhenAvailable = makeCsCounter(
    otel::metrics::MetricNames::kChangeStreamOptionFullDocumentBeforeChangeWhenAvailable,
    "changeStreams.option.fullDocumentBeforeChange.whenAvailable",
    "Number of change streams opened with fullDocumentBeforeChange=whenAvailable.");
auto& csScopeCluster = makeCsCounter(otel::metrics::MetricNames::kChangeStreamScopeCluster,
                                     "changeStreams.scope.cluster",
                                     "Number of cluster-scoped change streams opened.");
auto& csScopeDb = makeCsCounter(otel::metrics::MetricNames::kChangeStreamScopeDb,
                                "changeStreams.scope.db",
                                "Number of database-scoped change streams opened.");
auto& csScopeCollection = makeCsCounter(otel::metrics::MetricNames::kChangeStreamScopeCollection,
                                        "changeStreams.scope.collection",
                                        "Number of collection-scoped change streams opened.");

// Forces eager registration of the end-of-transaction metrics at static-initialization time, so
// they are visible in serverStatus (at zero) before any call site runs: the metrics tree is
// frozen shortly after startup. This TU is linked into both mongod and mongos, so the metrics
// appear wherever change streams can run.
auto& kEotRebuildsSucceeded = change_stream::endOfTransactionRebuildsSucceeded();
auto& kEotRebuildsFailed = change_stream::endOfTransactionRebuildsFailed();
auto& kEotRebuildTimeMicros = change_stream::endOfTransactionRebuildTimeMicros();
auto& kEotSynthesisTransactionsEvictedEntries =
    change_stream::endOfTransactionSynthesisTransactionsEvictedEntries();
auto& kEotSynthesisPbrtBumps = change_stream::endOfTransactionSynthesisPbrtBumps();
auto& kEotSynthesisTransactionsTracked =
    change_stream::endOfTransactionSynthesisTransactionsTracked();
auto& kEotSynthesisTransactionsTrackedBytes =
    change_stream::endOfTransactionSynthesisTransactionsTrackedBytes();
auto& kEotCompletedWithRemovedShards = change_stream::endOfTransactionCompletedWithRemovedShards();
auto& kEotLookbackDistanceExceeded = change_stream::endOfTransactionLookbackDistanceExceeded();
auto& kEotRequiredMissingMetadata = change_stream::endOfTransactionRequiredMissingMetadata();
auto& kEotEventEndOfTransactionTransformed = change_stream::eventEndOfTransactionTransformed();
auto& kEotEventEndOfTransactionEmitted = change_stream::eventEndOfTransactionEmitted();
auto& kEotEventEndOfTransactionControl = change_stream::eventEndOfTransactionControl();
auto& kEotAllowEndOfTransactionGauge = change_stream::endOfTransactionAllowEndOfTransactionGauge();

void incrementFullDocumentMetric(FullDocumentModeEnum mode) {
    switch (mode) {
        case FullDocumentModeEnum::kRequired:
            csOptFullDocumentRequired.add(1);
            break;
        case FullDocumentModeEnum::kUpdateLookup:
            csOptFullDocumentUpdateLookup.add(1);
            break;
        case FullDocumentModeEnum::kWhenAvailable:
            csOptFullDocumentWhenAvailable.add(1);
            break;
        default:
            break;
    }
}

void incrementFullDocumentBeforeChangeMetric(FullDocumentBeforeChangeModeEnum mode) {
    switch (mode) {
        case FullDocumentBeforeChangeModeEnum::kRequired:
            csOptFullDocumentBeforeChangeRequired.add(1);
            break;
        case FullDocumentBeforeChangeModeEnum::kWhenAvailable:
            csOptFullDocumentBeforeChangeWhenAvailable.add(1);
            break;
        default:
            break;
    }
}

void incrementShowEndOfTransactionMetric(ShowEndOfTransactionModeEnum mode) {
    switch (mode) {
        case ShowEndOfTransactionModeEnum::kWhenAvailable:
            csOptShowEndOfTransactionWhenAvailable.add(1);
            break;
        case ShowEndOfTransactionModeEnum::kRequired:
            csOptShowEndOfTransactionRequired.add(1);
            break;
        case ShowEndOfTransactionModeEnum::kOff:
            break;
    }
}

void incrementScopeMetric(ChangeStreamType type) {
    switch (type) {
        case ChangeStreamType::kAllDatabases:
            csScopeCluster.add(1);
            break;
        case ChangeStreamType::kDatabase:
            csScopeDb.add(1);
            break;
        case ChangeStreamType::kCollection:
            csScopeCollection.add(1);
            break;
    }
}

// Whether the user explicitly provided each resume option. These must be read before 'spec' is
// mutated (auto-setting startAtOperationTime for new streams, or replacing startAfter with
// resumeAfter for HWM tokens), otherwise server-injected values would be counted as user intent.
struct UserProvidedResumeOptions {
    explicit UserProvidedResumeOptions(const DocumentSourceChangeStreamSpec& spec)
        : resumeAfter(spec.getResumeAfter().has_value()),
          startAfter(spec.getStartAfter().has_value()),
          startAtOperationTime(spec.getStartAtOperationTime().has_value()) {}

    bool resumeAfter;
    bool startAfter;
    bool startAtOperationTime;
};

// If the user did not specify an explicit starting point, sets it to the current time, then adopts
// the higher of the stream's default token version and the client's token version. Returns the
// resume token resolved from the resulting spec.
ResumeTokenData initializeResumeState(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                      DocumentSourceChangeStreamSpec& spec) {
    // If the user did not specify an explicit starting point, set it to the current time.
    if (!spec.getResumeAfter() && !spec.getStartAfter() && !spec.getStartAtOperationTime()) {
        // Make sure we update the 'startAtOperationTime' in the 'spec' so that we serialize the
        // correct start point when sending it to the shards.
        spec.setStartAtOperationTime(DocumentSourceChangeStream::getStartTimeForNewStream(expCtx));
    }

    // If the stream's default version differs from the client's token version, adopt the higher.
    // This is the token version that will be used once the stream has passed the resume token.
    const auto clientToken = change_stream::resolveResumeTokenFromSpec(expCtx, spec);

    // endOfTransaction events cannot be represented with a v1 resume token, so fail the stream on
    // opening rather than silently upgrading the token version. Not validated when we are not
    // expecting to execute queries, such as during $queryStats.
    if (change_stream::showEndOfTransactionRequested(spec) &&
        expCtx->getMongoProcessInterface()->isExpectedToExecuteQueries()) {
        uassert(ErrorCodes::InvalidOptions,
                str::stream() << "The 'showEndOfTransaction' parameter to $changeStream requires "
                                 "resume token version 2 or higher, but the provided resume token "
                                 "has version "
                              << clientToken.version,
                clientToken.version >= 2);
    }

    expCtx->setChangeStreamTokenVersion(
        std::max(expCtx->getChangeStreamTokenVersion(), clientToken.version));

    // A stream that emits endOfTransaction events is required to use resume token format 2 or
    // higher (SERVER-139443), for the tokens it produces as well as for the client's resume token.
    // The two therefore share the same eventIdentifier layout, so comparing the client's resume
    // token against a token the stream generates is not decided by the version-specific encoding of
    // the event identity.

    // If the user explicitly requested to resume from a high water mark token, but its version
    // differs from the version chosen above, regenerate it with the new version. There is no need
    // for a resumed HWM stream to adopt the old token version for events at the same clusterTime.
    const bool tokenVersionsDiffer = (clientToken.version != expCtx->getChangeStreamTokenVersion());
    const bool isHighWaterMark = ResumeToken::isHighWaterMarkToken(clientToken);
    if (isHighWaterMark && tokenVersionsDiffer && (spec.getResumeAfter() || spec.getStartAfter())) {
        spec.setResumeAfter(ResumeToken(ResumeToken::makeHighWaterMarkToken(
            clientToken.clusterTime, expCtx->getChangeStreamTokenVersion())));
        spec.setStartAfter(boost::none);
    }

    // Obtain the resume token from the spec. This will be used when building the pipeline.
    return change_stream::resolveResumeTokenFromSpec(expCtx, spec);
}

// Configures the V2 change stream reader: records v2 shard targeting on CurOp and populates the
// supported control events for 'DocumentSourceChangeStreamTransform'.
void configureV2Reader(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                       const ChangeStream& changeStream,
                       DocumentSourceChangeStreamSpec& spec) {
    OperationContext* opCtx = expCtx->getOperationContext();

    // Record on CurOp so it rides onto the ClusterClientCursor at registration (mirroring
    // isChangeStreamQuery). The router getMore precondition uses this to kill-and-resume the
    // cursor on the v1 path if the IFR flag is later turned off.
    CurOp::get(opCtx)->debug().usesChangeStreamV2ShardTargeting = true;

    // Record whether the stream requires endOfTransaction events, so the router getMore
    // precondition can fail the cursor if the feature is turned off after the stream was opened.
    if (change_stream::isEndOfTransactionRequired(spec)) {
        CurOp::get(opCtx)->debug().requiresEndOfTransaction = true;
    }

    ChangeStreamReaderBuilder* readerBuilder =
        ChangeStreamReaderBuilder::get(opCtx->getServiceContext());
    tassert(10743908, "expecting ChangeStreamReaderBuilder to be available", readerBuilder);

    // Set supported control events for the 'DocumentSourceChangeStreamTransform' stage. That stage
    // will pick up the supported events from the change stream definition in the ExpressionContext
    // later.
    auto controlEventTypes = readerBuilder->getControlEventTypesOnDataShard(opCtx, changeStream);

    spec.setSupportedEvents(
        std::vector<std::string>(std::make_move_iterator(controlEventTypes.begin()),
                                 std::make_move_iterator(controlEventTypes.end())));
}

// Increments the per-option change stream feature counters exactly once per query, and only during
// actual execution, not query shape parsing.
void incrementChangeStreamFeatureMetrics(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                         const DocumentSourceChangeStreamSpec& spec,
                                         const ChangeStream& changeStream,
                                         const UserProvidedResumeOptions& userOptions) {
    if (!expCtx->getMongoProcessInterface()->isExpectedToExecuteQueries() ||
        !expCtx->updateChangeStreamFeatureCounters()) {
        return;
    }

    if (spec.getShowExpandedEvents().value_or(false)) {
        csOptShowExpandedEvents.add(1);
    }
    if (spec.getShowMigrationEvents().value_or(false)) {
        csOptShowMigrationEvents.add(1);
    }
    if (spec.getShowSystemEvents().value_or(false)) {
        csOptShowSystemEvents.add(1);
    }
    if (spec.getShowRawUpdateDescription().value_or(false)) {
        csOptShowRawUpdateDescription.add(1);
    }
    if (spec.getIgnoreRemovedShards().value_or(false)) {
        csOptIgnoreRemovedShards.add(1);
    }
    if (spec.getMatchCollectionUUIDForUpdateLookup().value_or(false)) {
        csOptMatchCollectionUUIDForUpdateLookup.add(1);
    }

    if (userOptions.resumeAfter) {
        csOptResumeAfter.add(1);
    }
    if (userOptions.startAfter) {
        csOptStartAfter.add(1);
    }
    if (userOptions.startAtOperationTime) {
        csOptStartAtOperationTime.add(1);
    }

    incrementFullDocumentMetric(spec.getFullDocument());
    incrementFullDocumentBeforeChangeMetric(spec.getFullDocumentBeforeChange());
    incrementShowEndOfTransactionMetric(
        spec.getShowEndOfTransaction().value_or(ShowEndOfTransactionModeEnum::kOff));
    incrementScopeMetric(changeStream.getChangeStreamType());

    // Prevent updating the feature counters again for the same query.
    expCtx->setUpdateChangeStreamFeatureCounters(false);
}

}  // namespace

REGISTER_LITE_PARSED_DOCUMENT_SOURCE(changeStream,
                                     DocumentSourceChangeStream::LiteParsed::parse,
                                     AllowedWithApiStrict::kConditionally);

// The $changeStream stage is an alias for many stages.
REGISTER_DOCUMENT_SOURCE_CONTAINER_WITH_STAGE_PARAMS_DEFAULT(changeStream,
                                                             DocumentSourceChangeStream,
                                                             ChangeStreamStageParams);

ALLOCATE_DOCUMENT_SOURCE_ID(_internalChangeStreamStage, DocumentSourceInternalChangeStreamStage::id)

bool DocumentSourceChangeStream::isAuthorizedForSystemJsEvents(OperationContext* opCtx,
                                                               const NamespaceString& nss) {
    if (!opCtx || !opCtx->getClient()) {
        // Without a client we cannot check authorization, so do not expose system.js.
        return false;
    }

    auto* client = opCtx->getClient();
    if (!AuthorizationSession::exists(client)) {
        // No authorization manager is set up for this service, so authorization is not enforced.
        return true;
    }

    const ActionSet actions{ActionType::find, ActionType::changeStream};
    constexpr auto systemJs = NamespaceString::kSystemDotJavascriptCollectionName;
    auto* authzSession = AuthorizationSession::get(client);
    switch (ChangeStream::getChangeStreamType(nss)) {
        case ChangeStreamType::kCollection:
            // A collection stream only matches its own namespace, which is authorized by the
            // privileges required to open the stream.
            return true;
        case ChangeStreamType::kDatabase:
            return authzSession->isAuthorizedForActionsOnResource(
                ResourcePattern::forExactNamespace(
                    NamespaceStringUtil::deserialize(nss.dbName(), systemJs)),
                actions);
        case ChangeStreamType::kAllDatabases:
            // Grants on system.js of individual databases are not considered: a whole-cluster
            // stream only shows system.js events if system.js is readable in every database.
            return authzSession->isAuthorizedForActionsOnResource(
                ResourcePattern::forCollectionName(nss.tenantId(), systemJs), actions);
    }
    MONGO_UNREACHABLE_TASSERT(13818300);
}

void DocumentSourceChangeStream::checkValueType(const Value v,
                                                const std::string_view fieldName,
                                                BSONType expectedType) {
    uassert(40532,
            str::stream() << "Entry field \"" << fieldName << "\" should be "
                          << typeName(expectedType) << ", found: " << typeName(v.getType()),
            (v.getType() == expectedType));
}

void DocumentSourceChangeStream::checkValueTypeOrMissing(const Value v,
                                                         const std::string_view fieldName,
                                                         BSONType expectedType) {
    if (!v.missing()) {
        checkValueType(v, fieldName, expectedType);
    }
}

std::string_view DocumentSourceChangeStream::resolveAllCollectionsRegex(
    const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    // We never expect this method to be called except when building a change stream pipeline.
    tassert(6189300,
            "Expected change stream spec to be set on the expression context",
            expCtx->getChangeStreamSpec());
    if (!expCtx->getChangeStreamSpec()->getShowSystemEvents()) {
        return DocumentSourceChangeStream::kRegexAllCollections;
    }

    // If 'showSystemEvents' is set, return a less stringent regex. system.js is only included if
    // the user is authorized to read it.
    return isAuthorizedForSystemJsEvents(expCtx->getOperationContext(),
                                         expCtx->getNamespaceString())
        ? DocumentSourceChangeStream::kRegexAllCollectionsShowSystemEvents
        : DocumentSourceChangeStream::kRegexAllCollectionsShowSystemEventsExceptSystemJs;
}

std::string DocumentSourceChangeStream::getNsRegexForChangeStream(
    const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    const auto& nss = expCtx->getNamespaceString();
    switch (ChangeStream::getChangeStreamType(nss)) {
        case ChangeStreamType::kCollection:
            // Match the target namespace exactly.
            return fmt::format("^{}$",
                               pcre_util::quoteMeta(NamespaceStringUtil::serialize(
                                   nss, expCtx->getSerializationContext())));
        case ChangeStreamType::kDatabase:
            // Match all namespaces that start with db name, followed by ".", then NOT followed by
            // '$' or 'system.' unless 'showSystemEvents' is set.
            return fmt::format("^{}\\.{}",
                               pcre_util::quoteMeta(DatabaseNameUtil::serialize(
                                   nss.dbName(), expCtx->getSerializationContext())),
                               resolveAllCollectionsRegex(expCtx));
        case ChangeStreamType::kAllDatabases:
            // Match all namespaces that start with any db name other than admin, config, or local,
            // followed by ".", then NOT '$' or 'system.' unless 'showSystemEvents' is set.
            return fmt::format("{}\\.{}", kRegexAllDBs, resolveAllCollectionsRegex(expCtx));
        default:
            MONGO_UNREACHABLE;
    }
}

BSONObj DocumentSourceChangeStream::getNsMatchObjForChangeStream(
    const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    const auto& nss = expCtx->getNamespaceString();
    if (ChangeStream::getChangeStreamType(nss) == ChangeStreamType::kCollection) {
        return BSON("" << NamespaceStringUtil::serialize(nss, expCtx->getSerializationContext()));
    }
    return BSON("" << BSONRegEx(getNsRegexForChangeStream(expCtx)));
}

std::string DocumentSourceChangeStream::getViewNsRegexForChangeStream(
    const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    const auto& nss = expCtx->getNamespaceString();
    switch (ChangeStream::getChangeStreamType(nss)) {
        case ChangeStreamType::kDatabase:
            // For a single database, match any events on the system.views collection on that
            // database.
            return fmt::format("^{}\\.system\\.views$",
                               pcre_util::quoteMeta(DatabaseNameUtil::serialize(
                                   nss.dbName(), expCtx->getSerializationContext())));
        case ChangeStreamType::kAllDatabases:
            // Match all system.views collections on all databases.
            return fmt::format("{}\\.system\\.views$", kRegexAllDBs);
        default:
            // We should never attempt to generate this regex for a single-collection stream.
            MONGO_UNREACHABLE_TASSERT(6394400);
    }
}

BSONObj DocumentSourceChangeStream::getViewNsMatchObjForChangeStream(
    const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    const auto& nss = expCtx->getNamespaceString();
    if (ChangeStream::getChangeStreamType(nss) == ChangeStreamType::kDatabase) {
        return BSON("" << fmt::format("{}.system.views",
                                      DatabaseNameUtil::serialize(
                                          nss.dbName(), expCtx->getSerializationContext())));
    }
    return BSON("" << BSONRegEx(getViewNsRegexForChangeStream(expCtx)));
}

std::string DocumentSourceChangeStream::getCollRegexForChangeStream(
    const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    const auto& nss = expCtx->getNamespaceString();
    switch (ChangeStream::getChangeStreamType(nss)) {
        case ChangeStreamType::kCollection:
            // Match the target collection exactly.
            return fmt::format("^{}$", pcre_util::quoteMeta(nss.coll()));
        case ChangeStreamType::kDatabase:
        case ChangeStreamType::kAllDatabases:
            // Match any collection; database filtering will be done elsewhere.
            return fmt::format("^{}", resolveAllCollectionsRegex(expCtx));
        default:
            MONGO_UNREACHABLE;
    }
}

BSONObj DocumentSourceChangeStream::getCollMatchObjForChangeStream(
    const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    const auto& nss = expCtx->getNamespaceString();
    if (ChangeStream::getChangeStreamType(nss) == ChangeStreamType::kCollection) {
        return BSON("" << nss.coll());
    }
    return BSON("" << BSONRegEx(getCollRegexForChangeStream(expCtx)));
}

std::string DocumentSourceChangeStream::getCmdNsRegexForChangeStream(
    const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    const auto& nss = expCtx->getNamespaceString();
    switch (ChangeStream::getChangeStreamType(nss)) {
        case ChangeStreamType::kCollection:
        case ChangeStreamType::kDatabase:
            // Match the target database command namespace exactly.
            return fmt::format("^{}$",
                               pcre_util::quoteMeta(NamespaceStringUtil::serialize(
                                   nss.getCommandNS(), SerializationContext::stateDefault())));
        case ChangeStreamType::kAllDatabases:
            // Match all command namespaces on any database.
            return fmt::format("{}\\.{}", kRegexAllDBs, kRegexCmdColl);
        default:
            MONGO_UNREACHABLE;
    }
}

BSONObj DocumentSourceChangeStream::getCmdNsMatchObjForChangeStream(
    const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    const auto& nss = expCtx->getNamespaceString();
    if (ChangeStream::getChangeStreamType(nss) != ChangeStreamType::kAllDatabases) {
        return BSON("" << NamespaceStringUtil::serialize(nss.getCommandNS(),
                                                         SerializationContext::stateDefault()));
    }
    return BSON("" << BSONRegEx(getCmdNsRegexForChangeStream(expCtx)));
}


Timestamp DocumentSourceChangeStream::getStartTimeForNewStream(
    const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    // If we do not have an explicit starting point, we should start from the latest majority
    // committed operation. If we are on mongoS and do not have a starting point, set it to the
    // current clusterTime so that all shards start in sync.
    auto replCoord = repl::ReplicationCoordinator::get(expCtx->getOperationContext());
    const auto currentTime = !expCtx->getInRouter()
        ? LogicalTime{replCoord->getMyLastAppliedOpTime().getTimestamp()}
        : [&] {
              const auto currentTime = VectorClock::get(expCtx->getOperationContext())->getTime();
              return currentTime.clusterTime();
          }();

    // We always start one tick beyond the most recent operation, to ensure that the stream does not
    // return it.
    return currentTime.addTicks(1).asTimestamp();
}

PrivilegeVector DocumentSourceChangeStream::LiteParsed::requiredPrivileges(
    bool isMongos, bool bypassDocumentValidation) const {
    PrivilegeVector privileges;
    if (_nss.isAdminDB() && _nss.isCollectionlessAggregateNS()) {
        // Watching a whole cluster.
        privileges.emplace_back(ResourcePattern::forAnyNormalResource(_nss.tenantId()), actions);
    } else if (_nss.isCollectionlessAggregateNS()) {
        // Watching a whole database.
        privileges.emplace_back(ResourcePattern::forDatabaseName(_nss.dbName()), actions);
    } else {
        // Watching a single collection. Note if this is in the admin database it will fail at parse
        // time.
        privileges.emplace_back(ResourcePattern::forExactNamespace(_nss), actions);
    }

    auto spec = DocumentSourceChangeStreamSpec::parse(_originalBson.embeddedObject(),
                                                      IDLParserContext("$changeStream"));
    if (spec.getUpdateLookupTarget() == UpdateLookupTargetEnum::kUUID) {
        // A UUID-keyed lookup can read a namespace other than the one the stream was authorized on
        // after a rename, so require the cluster-level direct-shard privilege.
        privileges.emplace_back(ResourcePattern::forClusterResource(_nss.tenantId()),
                                ActionType::issueDirectShardOperations);
    }
    return privileges;
}

void DocumentSourceChangeStream::LiteParsed::assertPermittedInAPIVersion(
    const APIParameters& apiParameters) const {
    if (!apiParameters.getAPIVersion() || *apiParameters.getAPIVersion() != "1" ||
        !apiParameters.getAPIStrict().value_or(false)) {
        return;
    }

    // None of the following $changeStream options are part of API Version 1.
    for (auto fieldName : {DocumentSourceChangeStreamSpec::kShowExpandedEventsFieldName,
                           DocumentSourceChangeStreamSpec::kShowRawUpdateDescriptionFieldName,
                           DocumentSourceChangeStreamSpec::kShowSystemEventsFieldName,
                           DocumentSourceChangeStreamSpec::kShowEndOfTransactionFieldName,
                           DocumentSourceChangeStreamSpec::kShowErrorsAsEventsFieldName}) {
        uassert(ErrorCodes::APIStrictError,
                str::stream() << "The '" << fieldName
                              << "' parameter to $changeStream is not supported in API Version 1",
                _originalBson.Obj()[fieldName].eoo());
    }
}

std::list<intrusive_ptr<DocumentSource>> DocumentSourceChangeStream::createFromBson(
    BSONElement elem, const intrusive_ptr<ExpressionContext>& expCtx) {
    uassert(50808,
            "$changeStream stage expects a document as argument",
            elem.type() == BSONType::object);

    auto spec = DocumentSourceChangeStreamSpec::parse(elem.embeddedObject(),
                                                      IDLParserContext("$changeStream"));

    // Make sure that it is legal to run this $changeStream before proceeding.
    DocumentSourceChangeStream::assertIsLegalSpecification(expCtx, spec);

    // Capture whether the user explicitly provided each resume option before 'spec' is mutated.
    const UserProvidedResumeOptions userOptions(spec);

    // Auto-set a start point for new streams and adopt the resume token's version.
    auto resumeToken = initializeResumeState(expCtx, spec);

    const auto& nss = expCtx->getNamespaceString();

    ChangeStream changeStream(
        fromIgnoreRemovedShardsParameter(static_cast<bool>(spec.getIgnoreRemovedShards())),
        ChangeStream::getChangeStreamType(nss),
        nss);

    ChangeStreamReaderVersionEnum changeStreamVersion =
        _determineChangeStreamReaderVersion(expCtx, resumeToken.clusterTime, spec, changeStream);

    // Override global change stream reader version with the version just determined.
    spec.setVersion(changeStreamVersion);

    if (changeStreamVersion == ChangeStreamReaderVersionEnum::kV2) {
        configureV2Reader(expCtx, changeStream, spec);
    }

    // Save a copy of the spec on the expression context. Used when building the oplog filter.
    expCtx->setChangeStreamSpec(spec);

    incrementChangeStreamFeatureMetrics(expCtx, spec, changeStream, userOptions);

    return change_stream::pipeline_helpers::buildPipeline(expCtx, spec, resumeToken);
}

ChangeStreamReaderVersionEnum DocumentSourceChangeStream::_determineChangeStreamReaderVersion(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    Timestamp atClusterTime,
    const DocumentSourceChangeStreamSpec& spec,
    const ChangeStream& changeStream) try {

    // If we are not on a router or are re-parsing the query for $queryStats, set reader version v1.
    if (!expCtx->getInRouter() ||
        !expCtx->getMongoProcessInterface()->isExpectedToExecuteQueries()) {
        return ChangeStreamReaderVersionEnum::kV1;
    }

    OperationContext* opCtx = expCtx->getOperationContext();

    // On a router, requesting endOfTransaction events forces the V2 reader with precise shard
    // targeting. There is no V1 fallback for sharded-cluster streams: if the V2 reader cannot be
    // used, the feature is unavailable and the stream fails rather than silently degrading.
    const bool requireV2 = change_stream::showEndOfTransactionRequested(spec);
    const auto assertV2ReaderAvailableForEndOfTransaction = [&] {
        uassert(ErrorCodes::InvalidOptions,
                "The 'showEndOfTransaction' parameter to $changeStream requires the V2 change "
                "stream reader",
                !requireV2);
    };

    // Check the IFR kill switch for v2 shard targeting. This is a runtime-toggleable flag that
    // allows emergency rollback of v2.
    const auto& ifrContext = expCtx->getIfrContext();
    const bool v2Enabled = ifrContext &&
        ifrContext->getSavedFlagValue(feature_flags::gFeatureFlagChangeStreamReaderV2);
    if (!v2Enabled) {
        assertV2ReaderAvailableForEndOfTransaction();
        return ChangeStreamReaderVersionEnum::kV1;
    }

    // Check feature flag 'featureFlagChangeStreamPreciseShardTargeting' that is required to enable
    // v2 change stream readers.
    if (!feature_flags::gFeatureFlagChangeStreamPreciseShardTargeting.isEnabled(
            VersionContext::getDecoration(opCtx),
            serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
        assertV2ReaderAvailableForEndOfTransaction();

        // Feature flag is disabled. Default to v1.
        return ChangeStreamReaderVersionEnum::kV1;
    }

    // If the user explicitly requested v1, honor it, unless endOfTransaction events were requested
    // (which forces the V2 reader).
    const auto& version = spec.getVersion();
    if (version.has_value() && *version == ChangeStreamReaderVersionEnum::kV1) {
        assertV2ReaderAvailableForEndOfTransaction();
        return ChangeStreamReaderVersionEnum::kV1;
    }

    // Otherwise (no version specified, or explicit v2), proceed with v2 prerequisite checks.
    ChangeStreamReaderBuilder* readerBuilder =
        ChangeStreamReaderBuilder::get(opCtx->getServiceContext());
    tassert(10743904, "expecting ChangeStreamReaderBuilder to be available", readerBuilder);

    DataToShardsAllocationQueryService* dataToShardsAllocationQueryService =
        DataToShardsAllocationQueryService::get(opCtx);
    tassert(10743906,
            "expecting DataToShardsAllocationQueryService to be available",
            dataToShardsAllocationQueryService);

    if (dataToShardsAllocationQueryService->getAllocationToShardsStatus(opCtx, atClusterTime) ==
        AllocationToShardsStatus::kNotAvailable) {
        assertV2ReaderAvailableForEndOfTransaction();

        // No shard placement information is available. Use v1 change stream reader.
        return ChangeStreamReaderVersionEnum::kV1;
    }

    // All requirements for using a v2 change stream reader are satisfied.
    return ChangeStreamReaderVersionEnum::kV2;
} catch (const DBException& ex) {
    // Log any error that we have caught while determining the change stream reader version.
    LOGV2_DEBUG(10743907,
                3,
                "caught exception while determining change stream reader version",
                "error"_attr = ex.toStatus());
    throw;
}

void DocumentSourceChangeStream::assertShowErrorsAsEventsAllowed(
    const intrusive_ptr<ExpressionContext>& expCtx, const DocumentSourceChangeStreamSpec& spec) {
    // The option crosses the wire and adds a new operation type, so it needs the enabling FCV.
    // Initial-sync nodes have no FCV set yet: check against the latest FCV there.
    uassert(ErrorCodes::QueryFeatureNotAllowed,
            "The $changeStream option 'showErrorsAsEvents' is not allowed in the current feature "
            "compatibility version",
            !spec.getShowErrorsAsEvents().value_or(false) ||
                feature_flags::gFeatureFlagChangeStreamEmitErrorEvents
                    .isEnabledUseLatestFCVWhenUninitialized(
                        VersionContext::getDecoration(expCtx->getOperationContext()),
                        serverGlobalParams.featureCompatibility.acquireFCVSnapshot()));
}

void DocumentSourceChangeStream::assertIsLegalSpecification(
    const intrusive_ptr<ExpressionContext>& expCtx, const DocumentSourceChangeStreamSpec& spec) {
    // We can only run on a replica set, or through mongoS. Confirm that this is the case.
    auto replCoord = repl::ReplicationCoordinator::get(expCtx->getOperationContext());
    uassert(40573,
            "The $changeStream stage is only supported on replica sets or mongos",
            expCtx->getInRouter() || (replCoord && replCoord->getSettings().isReplSet()));

    // The internal backfilling start point is set only by the router when it transparently rebuilds
    // a change stream after an end-of-transaction lookback. It is accepted only for a command that
    // came from the router or for the router's own internal rebuild, so consumer input carrying it
    // is rejected. 'fromRouter' is a request field, so do not treat it as proof of router
    // provenance on its own: also require an internal or direct client, which is what the router
    // uses to forward the command to the shards. The fail point lets tests exercise the rebuilt
    // stream's behavior without driving a real lookback.
    if (MONGO_unlikely(allowClientBackfillingStartAtOperationTime.shouldFail())) {
        change_stream::kEndOfTransactionRebuildState(expCtx->getOperationContext())
            .rebuildInProgress = true;
    }
    auto* client = expCtx->getOperationContext()->getClient();
    const bool fromRouter = expCtx->getFromRouter() &&
        (isInternalClient(client) || (client && client->isInDirectClient()));
    uassert(ErrorCodes::InvalidOptions,
            "The 'backfillingStartAtOperationTime' parameter to $changeStream is internal-only",
            !spec.getBackfillingStartAtOperationTime() || fromRouter ||
                change_stream::kEndOfTransactionRebuildState(expCtx->getOperationContext())
                    .rebuildInProgress);

    // We will not validate user specified options when we are not expecting to execute queries,
    // such as during $queryStats.
    if (!expCtx->getMongoProcessInterface()->isExpectedToExecuteQueries()) {
        return;
    }

    // 'showEndOfTransaction' may only be set to a value other than 'off' when the
    // end-of-transaction feature is available.
    if (change_stream::showEndOfTransactionRequested(spec)) {
        uassert(
            ErrorCodes::InvalidOptions,
            str::stream() << "The 'showEndOfTransaction' parameter to $changeStream requires the "
                             "'featureFlagEndOfTransactionChangeEventSynthesis' feature flag to be "
                             "enabled",
            feature_flags::gFeatureFlagEndOfTransactionChangeEventSynthesis.isEnabled());
    }

    assertShowErrorsAsEventsAllowed(expCtx, spec);

    // If 'allChangesForCluster' is true, the stream must be opened on the 'admin' database with
    // {aggregate: 1}.
    uassert(ErrorCodes::InvalidOptions,
            str::stream() << "A $changeStream with 'allChangesForCluster:true' may only be opened "
                             "on the 'admin' database, and with no collection name; found "
                          << expCtx->getNamespaceString().toStringForErrorMsg(),
            !spec.getAllChangesForCluster() ||
                (expCtx->getNamespaceString().isAdminDB() &&
                 expCtx->getNamespaceString().isCollectionlessAggregateNS()));

    // Prevent $changeStream from running on internal databases. A stream may run against the
    // 'admin' database iff 'allChangesForCluster' is true. A stream may run against the 'config'
    // database iff 'allowToRunOnConfigDB' is true.
    const bool isNotBannedInternalDB = !expCtx->getNamespaceString().isLocalDB() &&
        (!expCtx->getNamespaceString().isConfigDB() || spec.getAllowToRunOnConfigDB());
    uassert(
        ErrorCodes::InvalidNamespace,
        str::stream() << "$changeStream may not be opened on the internal "
                      << expCtx->getNamespaceString().dbName().toStringForErrorMsg() << " database",
        expCtx->getNamespaceString().isAdminDB() ? static_cast<bool>(spec.getAllChangesForCluster())
                                                 : isNotBannedInternalDB);

    // Prevent $changeStream from running on internal collections in any database. A stream may run
    // against the internal collections iff 'allowToRunOnSystemNS' is true and the stream is not
    // opened through a mongos process.
    uassert(ErrorCodes::InvalidNamespace,
            str::stream() << "$changeStream may not be opened on the internal "
                          << expCtx->getNamespaceString().toStringForErrorMsg() << " collection"
                          << (spec.getAllowToRunOnSystemNS() ? " through router" : ""),
            !expCtx->getNamespaceString().isSystem() ||
                (spec.getAllowToRunOnSystemNS() && !expCtx->getInRouter()));

    uassert(12888201,
            "matchCollectionUUIDForUpdateLookup may only be specified when fullDocument is "
            "'updateLookup'",
            !spec.getMatchCollectionUUIDForUpdateLookup() ||
                spec.getFullDocument() == FullDocumentModeEnum::kUpdateLookup);

    uassert(13996800,
            "updateLookupTarget may only be specified when fullDocument is 'updateLookup'",
            !spec.getUpdateLookupTarget() ||
                spec.getFullDocument() == FullDocumentModeEnum::kUpdateLookup);

    uassert(13996802,
            "updateLookupTarget and matchCollectionUUIDForUpdateLookup are mutually exclusive",
            !spec.getUpdateLookupTarget() || !spec.getMatchCollectionUUIDForUpdateLookup());

    // A routed stream cannot resolve a UUID acquisition without shard-version placement checks.
    if (spec.getUpdateLookupTarget() == UpdateLookupTargetEnum::kUUID) {
        uassert(13996809,
                "updateLookupTarget:'uuid' is not supported for streams opened through mongos",
                !expCtx->getInRouter() && !expCtx->getFromRouter());
    }

    uassert(50865,
            "Do not specify both 'resumeAfter' and 'startAfter' in a $changeStream stage",
            !spec.getResumeAfter() || !spec.getStartAfter());

    auto resumeToken = (spec.getResumeAfter() || spec.getStartAfter())
        ? change_stream::resolveResumeTokenFromSpec(expCtx, spec)
        : boost::optional<ResumeTokenData>();

    uassert(40674,
            "Only one type of resume option is allowed, but multiple were found",
            !(spec.getStartAtOperationTime() && resumeToken));

    uassert(ErrorCodes::InvalidResumeToken,
            "Attempting to resume a change stream using 'resumeAfter' is not allowed from an "
            "invalidate notification",
            !(spec.getResumeAfter() && resumeToken->fromInvalidate));

    // A resume token from a 'namespacePlacementChanged' control event cannot be used to resume a
    // change stream. These events are not exposed to users, so an event resume token referring to
    // one is not a valid resumption point. High-water-mark tokens are unaffected.
    uassert(ErrorCodes::InvalidResumeToken,
            "Attempting to resume a change stream from a 'namespacePlacementChanged' event is not "
            "allowed",
            !resumeToken || ResumeToken::isHighWaterMarkToken(*resumeToken) ||
                Value::compare(
                    resumeToken->eventIdentifier[DocumentSourceChangeStream::kOperationTypeField],
                    Value(DocumentSourceChangeStream::kNamespacePlacementChangedOpType),
                    nullptr) != 0);

    // If we are resuming a single-collection stream, the resume token should always contain a
    // UUID unless the token is from endOfTransaction event or a high water mark.
    uassert(ErrorCodes::InvalidResumeToken,
            "Attempted to resume a single-collection stream, but the resume token does not "
            "include a UUID",
            !resumeToken || resumeToken->uuid || !expCtx->isSingleNamespaceAggregation() ||
                ResumeToken::isHighWaterMarkToken(*resumeToken) ||
                Value::compare(resumeToken->eventIdentifier["operationType"],
                               Value("endOfTransaction"sv),
                               nullptr) == 0);
}

}  // namespace mongo
