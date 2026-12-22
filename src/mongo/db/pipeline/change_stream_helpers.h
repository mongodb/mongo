// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/document_metadata_fields.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/pipeline/change_stream_error_source.h"
#include "mongo/db/pipeline/document_source_change_stream.h"
#include "mongo/db/pipeline/document_source_change_stream_gen.h"
#include "mongo/db/pipeline/end_of_transaction_rebuild_state.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/modules.h"

#include <exception>
#include <string>
#include <string_view>

#include <boost/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {

class AggregateCommandRequest;

// Builds an operationType:"error" change stream event from the exception 'ex' being handled, using
// the failing change event in flight ('sourceEvent', the recorded identity of the error; its
// sort-key metadata provides the resume token, which user stages cannot modify). Fails closed with
// ChangeStreamFatalError if '_id' was modified, and rethrows 'ex' if 'sourceEvent' has no resume
// token. 'shardId', when set, is recorded under error.shardId.
Document makeChangeStreamErrorEvent(const DBException& ex,
                                    ChangeStreamErrorSource source,
                                    const Document& sourceEvent,
                                    boost::optional<ShardId> shardId = boost::none);

}  // namespace mongo

namespace mongo::change_stream {

/**
 * Returns whether the change stream synthesizes 'endOfTransaction' events for unprepared
 * (single-shard or replica-set) transactions, i.e. whether the
 * 'featureFlagEndOfTransactionChangeEventSynthesis' feature flag and the 'allowEndOfTransaction'
 * server parameter are both enabled and the stream opted in via 'showEndOfTransaction'. It is
 * resolved once, when the change stream stage that needs it is created, so that all of its
 * transaction iterators observe the same value even if the feature flag or the server parameter
 * change while the stream is open.
 */
bool isEndOfTransactionSynthesisEnabled(const boost::intrusive_ptr<ExpressionContext>& expCtx);

/**
 * Returns whether the user requested endOfTransaction events, i.e. whether the
 * 'showEndOfTransaction' option was set to a value other than 'off'.
 */
bool showEndOfTransactionRequested(const DocumentSourceChangeStreamSpec& spec);

/**
 * Returns whether the user requires endOfTransaction events, i.e. whether the
 * 'showEndOfTransaction' option was set to 'required'. Such a stream must fail when it reads a
 * transaction at its watched scope that carries no endOfTransaction metadata.
 */
bool isEndOfTransactionRequired(const DocumentSourceChangeStreamSpec& spec);

/**
 * Tests if we are currently running on a router or in a non-sharded replica set context.
 */
bool isRouterOrNonShardedReplicaSet(const boost::intrusive_ptr<ExpressionContext>& expCtx);

/**
 * Tests whether the change stream runs entirely on a shard mongod without a router, i.e. it is a
 * user-requested '$_passthroughToShard' or direct-to-mongod stream. Such a stream has no
 * router-side merge and cannot observe the transaction commits of the other participants of a
 * multi-shard transaction. A '$_passthroughToShard' cursor forwarded by a router is not
 * shard-local: its events are merged on the router.
 */
bool isShardLocalStream(const boost::intrusive_ptr<ExpressionContext>& expCtx);

/**
 * Adds (or replaces) the internal 'backfillingStartAtOperationTime' field on the '$changeStream'
 * stage of 'request', so that a rebuilt change stream scans the oplog from 'backfillFrom' while its
 * resume point remains the suppression point. When 'resumeToken' is non-empty, the existing resume
 * options are replaced with 'startAfter: resumeToken' (the client's current resume position), so a
 * rebuilt stream does not re-emit events the client has already received. 'startAfter' rather than
 * 'resumeAfter' is used because the current position may be an invalidate notification (a stream
 * opened with 'startAfter' an invalidate event that has not advanced), which 'resumeAfter' rejects.
 * When the stage carries no resume option and 'resolvedStartPoint' is set, an explicit
 * 'startAtOperationTime' is added so the rebuilt stream keeps the start point resolved for the
 * first attempt instead of re-resolving a later one.
 */
void setBackfillingStartOnChangeStreamStage(
    AggregateCommandRequest& request,
    Timestamp backfillFrom,
    const BSONObj& resumeToken = BSONObj(),
    boost::optional<Timestamp> resolvedStartPoint = boost::none);

/**
 * Extracts the resume token from the given spec. If a 'startAtOperationTime' is specified,
 * returns the equivalent high-watermark token. This method should only ever be called on a spec
 * where one of 'resumeAfter', 'startAfter', or 'startAtOperationTime' is populated.
 */
ResumeTokenData resolveResumeTokenFromSpec(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                           const DocumentSourceChangeStreamSpec& spec);

/**
 * The effective lookup identity for the 'updateLookup' post-image lookup: the explicit
 * 'updateLookupTarget' when set, else 'namespaceAndUUID' when the existing internal
 * 'matchCollectionUUIDForUpdateLookup' flag is set, else 'namespace'. The two options are mutually
 * exclusive (validated when the spec is parsed).
 */
UpdateLookupTargetEnum effectiveUpdateLookupTarget(const DocumentSourceChangeStreamSpec& spec);

/**
 * Returns true if 'collectionUUID' is a user-visible field of the change events produced for the
 * given change stream spec.
 */
bool shouldEmitCollectionUUIDForChangeEvent(const DocumentSourceChangeStreamSpec& spec);

/**
 * Returns true if this change stream is opted into 'showErrorsAsEvents'. Kept out of the generic
 * ExpressionContext so that class stays change-stream-agnostic.
 */
inline bool changeStreamShowsErrorsAsEvents(const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    const auto& spec = expCtx->getChangeStreamSpec();
    return spec && spec->getShowErrorsAsEvents().value_or(false);
}

/**
 * Records 'doc' on the ExpressionContext as the change stream event in flight above the transform
 * stage, so that a recoverable failure in a stage above it can later be reported against this
 * event. Error events ('operationType: "error"') are not recorded. A result without a resume token
 * (a single-element object sort key) clears the recorded event instead, so that a failure on it is
 * never attributed to an earlier event.
 *
 * The caller must only call this for streams opted in to 'showErrorsAsEvents'.
 */
void recordActiveEventIdentity(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                               const Document& doc);

/**
 * Clears the identity and the error source recorded on 'expCtx'. The two describe the same
 * in-flight event, so they are always cleared together: a stale source would label a later failure
 * wrongly, and a stale identity would attribute it to the wrong event.
 */
void clearActiveErrorState(const boost::intrusive_ptr<ExpressionContext>& expCtx);

// Returns true if 'doc' is an operationType:"error" change stream event.
bool isErrorEvent(const Document& doc);

/**
 * Builds an operationType:"error" resume-gap event under the client's requested resume token
 * 'requested', which it also uses as the sort key, so the gap is itself a valid resume point. The
 * event names the skipped span in 'error.skippedClusterTimeRange', from the token's clusterTime to
 * 'skippedTo'. 'earliestOplogTimestamp' and 'shardId' are recorded when set.
 *
 * 'scanStartTimestamp' is the timestamp the oplog scan started from (the lookback floor F for a
 * rebuilt stream, otherwise the resume point) and 'lookback' says whether the scan was a lookback;
 * both are recorded when set. The scan start is the timestamp that actually rolled off.
 *
 * 'resumeGapTimestamp' marks the event as a server-synthesized resume gap whose boundary drives
 * the retargeting: the metadata is forge-proof, so its presence is what the v1/v2 topology stages
 * trust. Leave unset for gap events which must not retarget the stream.
 */
Document makeResumeGapEvent(const ResumeTokenData& requested,
                            ErrorCodes::Error code,
                            std::string_view message,
                            Timestamp skippedTo,
                            boost::optional<Timestamp> earliestOplogTimestamp = boost::none,
                            boost::optional<Timestamp> scanStartTimestamp = boost::none,
                            boost::optional<ShardId> shardId = boost::none,
                            boost::optional<bool> lookback = boost::none,
                            boost::optional<Timestamp> resumeGapTimestamp = boost::none);

// Builds an invalidate event for 'resumeTokenData': the token as '_id' and sort key, carrying
// the cluster time and wall time (when present) of 'sourceDoc'.
Document makeInvalidateEvent(const ResumeTokenData& resumeTokenData, const Document& sourceDoc);

// If 'errorEvent' has an invalidate's resume token, clears its 'fromInvalidate' bit, so resuming
// from the error event does not skip the invalidate. Otherwise returns 'errorEvent' unchanged.
Document withPreInvalidateResumeToken(const Document& errorEvent);

// Classifies a failed enrichment lookup: marks it as an internal-pipeline error event, or makes the
// stream fail closed (required image, internal check).
void classifyLookupFailure(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                           const DBException& ex,
                           bool isRequiredImageFailure);

// Runs a lookup and classifies any failure before rethrowing it.
template <typename Fn>
auto runLookupAndClassifyFailure(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                 bool isRequiredMode,
                                 Fn&& fn) -> decltype(fn()) {
    try {
        return fn();
    } catch (const DBException& ex) {
        classifyLookupFailure(expCtx, ex, isRequiredMode);
        throw;
    }
}

// Whether 'event' is at the client's resume token. A router swallows that event, so an error event
// a shard rebuilds for it, after a client resumed from the error event, is not delivered again.
bool isClientResumeToken(const Document& event, const ExpressionContext& expCtx);

// The error source recorded on 'expCtx' for the in-flight failure; a failure with none recorded
// comes from the user stages.
ChangeStreamErrorSource activeErrorSource(const ExpressionContext& expCtx);

// Builds an operationType:"error" event for a recoverable failure, using the identity and error
// source recorded on 'expCtx'. Returns boost::none when the stream is not opted in, no identity is
// recorded, or the error is not convertible (the caller rethrows). Pure: it does not mutate
// 'expCtx'; the caller owns clearing the recorded identity/source slots.
boost::optional<Document> tryBuildErrorEvent(const DBException& ex,
                                             const boost::intrusive_ptr<ExpressionContext>& expCtx);

// Builds an error event for an event that exceeded the BSON size limit. Reads the identity off
// 'doc' itself, since the pipeline's identity slot has already been cleared. Returns boost::none
// when the stream is not opted in.
boost::optional<Document> tryBuildOversizedEventError(
    const DBException& ex,
    const Document& doc,
    const boost::intrusive_ptr<ExpressionContext>& expCtx);

// Counts one delivered error event under changeStreams.error.converted.<kind>. The builders above
// do not count, since a resume stage may still swallow the event they built: the caller counts once
// it knows the event is delivered. Each error event is counted once, on the node that builds it.
// The leaves of changeStreams.error.converted. The pipeline leaves follow the error event's source;
// the others are named after the error the event reports.
enum class ChangeStreamConvertedError {
    kUserPipeline,
    kInternalPipeline,
    kHistoryLost,
    kResumedTokenFilteredOut,
    kBsonObjectTooLarge,
};
void countConvertedErrorEvent(ChangeStreamConvertedError kind);

// The leaf for an error event built by 'tryBuildErrorEvent()' from the failure in flight on
// 'expCtx'.
ChangeStreamConvertedError activeConvertedError(const ExpressionContext& expCtx);

// The result of serializing a change stream event the way the plan executor will.
struct SerializedChangeStreamEvent {
    // The BSON the plan executor emits for the (possibly converted) event.
    BSONObj rawEvent;
    // The event's metadata (e.g. the resume-token sort key), kept separately so it can be
    // re-attached when 'rawEvent' does not carry the metadata fields.
    DocumentMetadataFields metadata;
    // Whether 'rawEvent' carries the metadata fields (mirrors the executor's serialization mode).
    bool withMetadata;
};

// Serializes a change stream event as the plan executor will, converting an oversized event into
// an error event and counting changeStreams.largeEventsFailed. Shared so the handling cannot
// diverge.
SerializedChangeStreamEvent serializeChangeStreamEventForExecutor(
    Document event, const boost::intrusive_ptr<ExpressionContext>& expCtx);

// Increments changeStreams.largeEventsFailed (kept separate so the executor's flag-off fast path
// preserves the metric without invoking the serialization helper on every event).
void incrementLargeEventsFailedMetric();

// Wraps 'serialized' as a BSON-backed Document so the executor's serialization is a cached no-op,
// while preserving the event metadata (resume-token sort key, control-event flag).
Document makeExecutorReadyChangeStreamEvent(SerializedChangeStreamEvent serialized);

// Transient infrastructure failures (stale routing, snapshot, write conflict, lock, shard
// availability, oplog position, cancellation) always propagate, also with showErrorsAsEvents:true:
// converting one would skip an event that a resume would deliver.
inline bool isTransientChangeStreamError(ErrorCodes::Error code) {
    if (ErrorCodes::isA<ErrorCategory::SnapshotError>(code) ||
        ErrorCodes::isA<ErrorCategory::CancellationError>(code) ||
        ErrorCodes::isA<ErrorCategory::NotPrimaryError>(code) ||
        ErrorCodes::isA<ErrorCategory::ShutdownError>(code) ||
        ErrorCodes::isA<ErrorCategory::StaleShardVersionError>(code))
        return true;
    switch (code) {
        case ErrorCodes::StaleDbVersion:
        case ErrorCodes::ShardNotFound:
        case ErrorCodes::MovePrimaryInProgress:
        case ErrorCodes::ShardCannotRefreshDueToLocksHeld:
        case ErrorCodes::FailedToSatisfyReadPreference:
        case ErrorCodes::WriteConflict:
        case ErrorCodes::TemporarilyUnavailable:
        case ErrorCodes::LockBusy:
        case ErrorCodes::CappedPositionLost:
        case ErrorCodes::OplogQueryMinTsMissing:
            return true;
        default:
            return false;
    }
}

// Returns true for a code absent from the ErrorCodes registry, i.e. a numeric tassert/uassert
// location code. Only the enrichment lookups treat these as fail-closed internal checks: user
// stages raise many document-scoped failures with location codes, which must stay convertible.
inline bool isUnregisteredErrorCode(ErrorCodes::Error code) {
    return ErrorCodes::fromString(ErrorCodes::errorString(code)) != code;
}

// Returns true if a document-scoped failure may be converted into an operationType:"error" event
// when showErrorsAsEvents:true. False for infrastructure errors that must propagate regardless of
// the option, and for server-internal errors that must never reach the client as an event.
inline bool isConvertibleChangeStreamError(ErrorCodes::Error code) {
    if (ErrorCodes::isA<ErrorCategory::Interruption>(code))
        return false;
    if (ErrorCodes::isA<ErrorCategory::RetriableError>(code))
        return false;
    if (ErrorCodes::isA<ErrorCategory::NetworkError>(code))
        return false;
    if (ErrorCodes::isA<ErrorCategory::NeedRetargettingError>(code))
        return false;
    if (ErrorCodes::isA<ErrorCategory::CursorInvalidatedError>(code))
        return false;
    if (ErrorCodes::isA<ErrorCategory::ExceededTimeLimitError>(code))
        return false;
    if (isTransientChangeStreamError(code))
        return false;
    // InternalOnly codes must never be returned to the client, so they must never be embedded in
    // an error event. SystemOverloadedError is transient infrastructure pressure, not a
    // document-scoped failure. InternalError is a server bug.
    if (ErrorCodes::isA<ErrorCategory::InternalOnly>(code))
        return false;
    if (ErrorCodes::isA<ErrorCategory::SystemOverloadedError>(code))
        return false;
    if (code == ErrorCodes::InternalError)
        return false;
    // Within NonResumableChangeStreamError, only these are truly unrecoverable:
    if (code == ErrorCodes::ChangeStreamFatalError)
        return false;
    if (code == ErrorCodes::ChangeStreamEndOfTransactionEvicted)
        return false;
    if (code == ErrorCodes::ShardRemovedError)
        return false;
    // Change stream control flow; never thrown by user stages.
    if (code == ErrorCodes::RetryChangeStream || code == ErrorCodes::ChangeStreamInvalidated ||
        code == ErrorCodes::ChangeStreamStartAfterInvalidate)
        return false;
    // Data corruption: never convert into an error event, which would silently skip the
    // corrupted event -- the stream must fail closed instead.
    if (code == ErrorCodes::DataCorruptionDetected)
        return false;
    return true;
}

/**
 * Creates endOfTransaction no-op oplog entry
 */
[[MONGO_MOD_NEEDS_REPLACEMENT]]
repl::MutableOplogEntry createEndOfTransactionOplogEntry(
    const LogicalSessionId& lsid,
    const TxnNumber& txnNumber,
    const std::vector<NamespaceString>& affectedNamespaces,
    Timestamp timestamp,
    Date_t wallClock);

/**
 * Builds the user-visible 'endOfTransaction' change event from the transaction identity and the
 * stream options. It is shared by the shard-side event transform (which serializes the synthesized
 * or coordinator-written 'o2.endOfTransaction' oplog entry) and the router-side synthesis stage
 * (which turns the shards' accounting control events into the event), so that the two paths cannot
 * diverge in the fields they emit. 'resumeToken' is used as both the event's '_id' and its sort
 * key. The 'commitTimestamp' field is emitted only when 'showCommitTimestamp' is set and a commit
 * timestamp is available, and the 'operationDescription' field only when 'showExpandedEvents' is
 * set. 'lsid' and 'txnNumber' are optional so the shard-side caller can tolerate a malformed
 * 'o2.endOfTransaction' entry that omits the transaction identity, as other oplog fields are
 * tolerated; the router-side caller always supplies both.
 */
Document makeEndOfTransactionChangeEvent(const Value& resumeToken,
                                         Timestamp clusterTime,
                                         Date_t wallTime,
                                         boost::optional<LogicalSessionId> lsid,
                                         boost::optional<TxnNumber> txnNumber,
                                         boost::optional<Timestamp> commitTimestamp,
                                         bool showExpandedEvents,
                                         bool showCommitTimestamp);

/**
 * Represents the change stream operation types that are NOT guarded behind the 'showExpandedEvents'
 * flag.
 */
static const std::set<std::string_view> kClassicOperationTypes =
    std::set<std::string_view>{DocumentSourceChangeStream::kUpdateOpType,
                               DocumentSourceChangeStream::kDeleteOpType,
                               DocumentSourceChangeStream::kReplaceOpType,
                               DocumentSourceChangeStream::kInsertOpType,
                               DocumentSourceChangeStream::kDropCollectionOpType,
                               DocumentSourceChangeStream::kRenameCollectionOpType,
                               DocumentSourceChangeStream::kDropDatabaseOpType,
                               DocumentSourceChangeStream::kInvalidateOpType,
                               DocumentSourceChangeStream::kReshardBeginOpType,
                               DocumentSourceChangeStream::kReshardBlockingWritesOpType,
                               DocumentSourceChangeStream::kReshardDoneCatchUpOpType};
}  // namespace mongo::change_stream
