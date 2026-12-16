// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/cancelable_operation_context.h"
#include "mongo/db/hierarchical_cancelable_operation_context_factory.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/primary_only_service.h"
#include "mongo/db/s/forwardable_operation_metadata.h"
#include "mongo/db/s/primary_only_service_helpers/operation_session_tracker.h"
#include "mongo/db/s/resharding/coordinator_document_gen.h"
#include "mongo/db/s/resharding/resharding_coordinator_dao.h"
#include "mongo/db/s/resharding/resharding_coordinator_service_util.h"
#include "mongo/db/s/resharding/resharding_coordinator_transition_validation.h"
#include "mongo/db/s/resharding/resharding_donor_post_cloning_delta_collector.h"
#include "mongo/db/s/resharding/resharding_recipient_post_cloning_delta_collector.h"
#include "mongo/db/s/resharding/shardsvr_resharding_commands_gen.h"
#include "mongo/executor/async_rpc.h"
#include "mongo/otel/telemetry_context.h"
#include "mongo/otel/traces/span/span.h"
#include "mongo/util/modules.h"

#include <mutex>
#include <shared_mutex>
#include <vector>

namespace mongo {

class FixedFCVRegion;

namespace resharding {
class CoordinatorCommitMonitor;
}  // namespace resharding

class ReshardingCoordinatorService;
class ReshardingCoordinatorExternalState;
class ReshardingCoordinatorObserver;
class ReshardingMetrics;
class ServiceContext;

/**
 * Construct to encapsulate cancellation tokens and related semantics on the ReshardingCoordinator.
 */
class CoordinatorCancellationTokenHolder {
public:
    CoordinatorCancellationTokenHolder(CancellationToken stepdownToken)
        : _stepdownToken(stepdownToken),
          _abortSource(CancellationSource(stepdownToken)),
          _abortToken(_abortSource.token()),
          _commitMonitorCancellationSource(CancellationSource(_abortToken)),
          _quiesceCancellationSource(CancellationSource(_stepdownToken)) {}

    /**
     * Returns whether the any token has been canceled.
     */
    bool isCanceled() {
        std::shared_lock rLock(_abortMutex);  // NOLINT
        return _stepdownToken.isCanceled() || _abortToken.isCanceled();
    }

    /**
     * Returns whether the stepdownToken has been canceled, indicating that the shard's underlying
     * replica set node is stepping down or shutting down.
     */
    bool isSteppingOrShuttingDown() {
        return _stepdownToken.isCanceled();
    }

    /**
     * Returns whether the operation has been aborted or the node is stepping down/shutting down.
     * Since the abort token is a child of the stepdown token, this is equivalent to checking
     * whether the abort token has been canceled.
     */
    bool isAbortedOrSteppingDown() {
        return _abortToken.isCanceled();
    }

    /**
     * Cancels the source for the abort token and sets the abort reason to indicate that the
     * resharding operation has been aborted.
     */
    void abort(Status reason);

    void cancelCommitMonitor() {
        _commitMonitorCancellationSource.cancel();
    }

    void cancelQuiescePeriod() {
        _quiesceCancellationSource.cancel();
    }

    /**
     * Returns the cancellation token for the donor documentsToCopy fetch, creating the source on
     * the first call. Must be called before cancelDocumentFetch.
     */
    CancellationToken createDocumentFetchToken() {
        if (!_fetchCancellationSource) {
            _fetchCancellationSource.emplace(_abortToken);
        }
        return _fetchCancellationSource->token();
    }

    void cancelDocumentFetch() {
        if (_fetchCancellationSource) {
            _fetchCancellationSource->cancel();
        }
    }

    boost::optional<Status> getAbortReason() const;

    const CancellationToken& getStepdownToken() {
        return _stepdownToken;
    }

    const CancellationToken& getAbortToken() {
        return _abortToken;
    }

    CancellationToken getCommitMonitorToken() {
        return _commitMonitorCancellationSource.token();
    }

    CancellationToken getCancelQuiesceToken() {
        return _quiesceCancellationSource.token();
    }

private:
    // The token passed in by the PrimaryOnlyService runner that is canceled when this shard's
    // underlying replica set node is stepping down or shutting down.
    CancellationToken _stepdownToken;

    mutable std::shared_mutex _abortMutex;  // NOLINT
    // The source created by inheriting from the stepdown token.
    CancellationSource _abortSource;
    // The token to wait on in cases where a user wants to wait on either a resharding operation
    // being aborted explicitly by the user or implicitly by the coordinator itself after hitting
    // an error, or the replica set node stepping/shutting down.
    CancellationToken _abortToken;
    // The abort reason if reshadring operation has been aborted.
    boost::optional<Status> _abortReason;

    // The source created by inheriting from the abort token.
    // Provides the means to cancel the commit monitor (e.g., due to receiving the commit command).
    CancellationSource _commitMonitorCancellationSource;

    // A source created by inheriting from the stepdown token.
    // Provides the means to cancel the quiesce period.
    CancellationSource _quiesceCancellationSource;

    // A source created by inheriting from the abort token.
    // Provides the means to cancel the background documentsToCopy fetch once cloning is done.
    boost::optional<CancellationSource> _fetchCancellationSource;
};

class ReshardingCoordinator final
    : public repl::PrimaryOnlyService::TypedInstance<ReshardingCoordinator>,
      public OperationSessionPersistence {
public:
    struct AbortRequest {
        Status reason;
        resharding::AbortType type;
    };

    explicit ReshardingCoordinator(
        ReshardingCoordinatorService* coordinatorService,
        const ReshardingCoordinatorDocument& coordinatorDoc,
        std::shared_ptr<ReshardingCoordinatorExternalState> externalState,
        ServiceContext* serviceContext);
    ~ReshardingCoordinator() override = default;

    /**
     * Same as PrimaryOnlyService::TypedInstance::getOrCreate, but requires the caller to hold a
     * FixedFCVRegion for the duration of the call, since the coordinator's creation must not race
     * with an FCV transition.
     */
    static std::shared_ptr<ReshardingCoordinator> getOrCreate(OperationContext* opCtx,
                                                              repl::PrimaryOnlyService* service,
                                                              BSONObj initialState,
                                                              const FixedFCVRegion& fcvRegion,
                                                              bool checkOptions = true);

    SemiFuture<void> run(std::shared_ptr<executor::ScopedTaskExecutor> executor,
                         const CancellationToken& token) noexcept override;

    void interrupt(Status status) override {}

    /**
     * Attempts to cancel the underlying resharding operation using the abort token.
     * If the request specifies 'skipQuiescePeriod', will also skip the quiesce period used to
     * allow retries.
     */
    void abort(AbortRequest abortRequest);

    /*
     * Sets _coordinatorDoc equal to the supplied doc.
     */
    void _installCoordinatorDoc(const ReshardingCoordinatorDocument& doc);

    /**
     * Replace in-memory representation of the CoordinatorDoc and logs state transition.
     */
    void installCoordinatorDocOnStateTransition(OperationContext* opCtx,
                                                const ReshardingCoordinatorDocument& doc);

    CommonReshardingMetadata getMetadata() const {
        return _metadata;
    }

    /**
     * Returns true if this instance was recovered from a coordinator document that had already
     * reached kQuiesced, i.e. the resharding operation it represents finished on a previous
     * primary.
     */
    bool isRecoveryInQuiesce() const {
        return _isRecoveryInQuiesce;
    }

    /**
     * Returns a Future that will be resolved when all work associated with this Instance has
     * completed running.
     */
    SharedSemiFuture<void> getCompletionFuture() const {
        return _completionPromise.getFuture();
    }

    /**
     * Returns a Future that will be resolved when the service has written the coordinator doc to
     * storage
     */
    SharedSemiFuture<void> getCoordinatorDocWrittenFuture() const {
        return _coordinatorDocWrittenPromise.getFuture();
    }

    /**
     * Returns a Future that will be resolved when the service has finished its quiesce period
     * and deleted the coordinator document.
     */
    SharedSemiFuture<void> getQuiescePeriodFinishedFuture() const {
        return _quiescePeriodFinishedPromise.getFuture();
    }

    boost::optional<BSONObj> reportForCurrentOp(
        MongoProcessInterface::CurrentOpConnectionsMode,
        MongoProcessInterface::CurrentOpSessionsMode) noexcept override;

    /**
     * This coordinator will not enter the critical section until this member
     * function is called at least once. There are two ways this is called:
     *
     * - Metrics-based heuristics will automatically call this at a strategic
     *   time chosen to minimize the critical section's time window.
     *
     * - The "commitReshardCollection" command is an elaborate wrapper for this
     *   function, providing a shortcut to make the critical section happen
     *   sooner, even if it takes longer to complete.
     */
    void onOkayToEnterCritical();

    std::shared_ptr<ReshardingCoordinatorObserver> getObserver();

    void checkIfOptionsConflict(const BSONObj& stateDoc) const final {}

private:
    struct ChunksAndZones {
        std::vector<ChunkType> initialChunks;
        std::vector<TagsType> newZones;
    };

    /**
     * Enumeration driving the composition of the change event (in particular, the reference to the
     * zone list generated by this operation) within _generateCommitNotificationForChangeStreams().
     * TODO (SERVER-98118): remove this enum (assuming 'BeforeWriteOnCatalog' behavior on each use)
     * once v9.0 become last-lts.
     */
    enum class ChangeStreamCommitNotificationMode {
        BeforeWriteOnCatalog,
        AfterWriteOnCatalogLegacy
    };

    /**
     * Helper to construct an opCtx and set non-deprioritizable state if needed.
     */
    CancelableOperationContext _makeOperationContext() const;

    /**
     * Re-reads config.reshardingOperations into memory after the caller has completed a durable
     * coordinator catalog write.
     */
    void _installCoordinatorDocFromCatalog();

    /**
     * Construct the initial chunks splits and write down the initial coordinator state to storage.
     */
    ExecutorFuture<void> _initializeCoordinator(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Helper to stop in-progress chunk migrations and prevent new ones from starting.
     */
    void _stopMigrations(const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Re-enables chunk migrations on the source namespace during teardown.
     */
    void _resumeMigrations(OperationContext* opCtx);

    /**
     * Runs resharding up through preparing to persist the decision.
     */
    ExecutorFuture<ReshardingCoordinatorDocument> _runUntilReadyToCommit(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        std::shared_ptr<otel::TelemetryContext> telemetryCtx);

    /**
     * Runs resharding through persisting the decision until cleanup.
     */
    ExecutorFuture<void> _commitAndFinishReshardOperation(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        const ReshardingCoordinatorDocument& updatedCoordinatorDoc);

    /**
     * Inform all of the donors and recipients of this resharding operation to begin.
     */
    ExecutorFuture<void> _tellAllParticipantsReshardingStarted(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Runs abort cleanup logic when only the coordinator is aware of the resharding operation.
     *
     * Only safe to call if an unrecoverable error is encountered before the coordinator completes
     * its transition to kPreparingToDonate.
     */
    ExecutorFuture<void> _onAbortCoordinatorOnly(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor, const Status& status);

    /*
     * Runs abort cleanup logic once the coordinator has transitioned to kPreparingToDonate, which
     * is when the participants become known. They may not yet be aware of the operation; a shard
     * without a state machine for it ignores the abort.
     */
    ExecutorFuture<void> _onAbortCoordinatorAndParticipants(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor, const Status& status);

    /**
     * Checks if the new shard key is same as the existing one in order to return early and avoid
     * redundant work.
     */
    ExecutorFuture<bool> _isReshardingOpRedundant(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Runs resharding operation to completion from _initializeCoordinator().
     */
    ExecutorFuture<void> _runReshardingOp(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        std::shared_ptr<otel::TelemetryContext> telemetryCtx);

    /**
     * Keep the instance in a quiesced state in order to handle retries.
     */
    ExecutorFuture<void> _quiesce(const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
                                  Status status);

    /**
     * To be called upon stepup after initializing the CancellationTokenHolder.
     * - If the coordinator is in the "aborting", cancels the source for the abort token and sets
     *   the abort reason based on the reason in the state doc.
     * - Else if coordinator is in the "quiesced" state, cancels the source for the abort token
     *   and sets the abort reason to a placeholder quiesce abort reason.
     * - Else if the is an abort request, cancels the source for the abort token and sets the abort
     *   reason based on the request.
     * - Otherwise, does nothing.
     */
    void _abortIfCoordinatorInAbortingOrQuiescingOrRequested(
        const boost::optional<AbortRequest>& abortRequest);

    /**
     * Inserts the coordinator document into config.reshardingOperations.
     *
     * Transitions to 'kInitializing'.
     */
    void _insertCoordDocAndChangeOrigCollEntry();

    /**
     * Calculates the participant shards and target chunks under the new shard key, then does the
     * following writes:
     * 1. Updates the coordinator state to 'kPreparingToDonate'.
     * 2. Inserts an entry into config.collections for the temporary collection
     * 3. Inserts entries into config.chunks for ranges based on the new shard key
     * 4. Upserts entries into config.tags for any zones associated with the new shard key
     *
     * Transitions to 'kPreparingToDonate'.
     */
    void _calculateParticipantsAndChunksThenWriteToDisk();

    /**
     * Waits on _reshardingCoordinatorObserver to notify that all donors have picked a
     * minFetchTimestamp and are ready to donate. Transitions to 'kCloning'.
     */
    ExecutorFuture<void> _awaitAllDonorsReadyToDonate(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Starts a new coordinator commit monitor to periodically query recipient shards for the
     * remaining operation time, and engage the critical section as soon as the remaining time falls
     * below a configurable threshold (i.e., `remainingReshardingOperationTimeThresholdMillis`).
     */
    void _startCommitMonitor(const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Waits for all background futures to halt on cleanup.
     */
    ExecutorFuture<void> _drainBackgroundFutures(Status outerStatus);

    /**
     * Launches donor validation work:
     *   1. Starts change-stream monitors on all donor shards.
     *   2. Fires off the documentsToCopy fetch from donors.
     */
    void _launchDonorValidations(const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
                                 std::shared_ptr<otel::TelemetryContext> telemetryCtx);

    /**
     * If verification is enabled, fetches the number of documents to clone from all donor shards.
     * Returns the per-shard counts.
     */
    ExecutorFuture<std::map<ShardId, int64_t>> _fetchNumDocumentsToCloneFromDonors(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Waits for documentsToCopy fetch to complete, then verifies the cloned document count. Skips
     * verification if the fetch times out or fails.
     */
    ExecutorFuture<void> _verifyClonedCollection(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Waits on _reshardingCoordinatorObserver to notify that all recipients have finished
     * cloning. Transitions to 'kApplying'.
     */
    ExecutorFuture<void> _awaitAllRecipientsFinishedCloning(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Waits on _reshardingCoordinatorObserver to notify that all recipients have finished
     * applying oplog entries. Transitions to 'kBlockingWrites'.
     */
    ExecutorFuture<void> _awaitAllRecipientsFinishedApplying(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Computes the final document count for each donor shard from the given per-shard delta map
     * and persists the result in the coordinator state document.
     */
    void _persistDonorDocumentsDelta(OperationContext* opCtx,
                                     std::map<ShardId, int64_t> documentsDelta);

    /**
     * Computes each recipient's documentsFinal = numDocumentsCloned + delta, and persists the
     * result in the coordinator state document.
     */
    void _persistRecipientDocumentsDelta(OperationContext* opCtx,
                                         const std::map<ShardId, int64_t>& recipientDelta);

    /**
     * Waits on _reshardingCoordinatorObserver to notify that all recipients have entered
     * strict-consistency.
     */
    ExecutorFuture<ReshardingCoordinatorDocument> _awaitAllRecipientsInStrictConsistency(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * If verification is enabled, fetches the latest coordinator doc from disk and runs the final
     * collection verification check. Returns the (possibly refreshed) coordinator document.
     */
    ReshardingCoordinatorDocument _verifyFinalCollection(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        ReshardingCoordinatorDocument coordinatorDocChangedOnDisk);

    /**
     * Sets the callback handle for scheduled work to handle critical section timeout.
     */
    void _setCriticalSectionTimeoutCallback(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        Date_t criticalSectionExpiresAt);

    /**
     * Does the following writes:
     * 1. Updates the config.collections entry for the new sharded collection
     * 2. Updates config.chunks entries for the new sharded collection
     *
     * Transitions to 'kCommitting'.
     */
    void _commit(const ReshardingCoordinatorDocument& updatedDoc);

    /**
     * Requests to one of the participants that would be targeted by change stream readers
     * to emit a notification about the upcoming commit of this reshardCollection operation.
     * TODO (SERVER-98118): remove the preCommitNotification (assuming a true value) once v9.0
     * become last-lts.
     */
    void _generateCommitNotificationForChangeStreams(
        OperationContext* opCtx,
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        ChangeStreamCommitNotificationMode mode);

    /**
     * Requests to one of the participants that may be currently targeted by change stream readers
     * to emit a notification about the placement change cause by the commit of this
     * reshardCollection operation.
     */
    void _generatePlacementChangeNotificationForChangeStreams(
        OperationContext* opCtx, const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Waits on _reshardingCoordinatorObserver to notify that:
     * 1. All recipient shards have renamed the temporary collection to the original collection
     *    namespace or have finished aborting, and
     * 2. All donor shards that were not also recipient shards have dropped the original
     *    collection or have finished aborting.
     *
     * Transitions to 'kDone'.
     */
    ExecutorFuture<void> _awaitAllParticipantShardsDone(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Updates the entry for this resharding operation in config.reshardingOperations and the
     * catalog entries for the original and temporary namespaces in config.collections.
     */
    void _updateCoordinatorDocStateAndCatalogEntries(
        resharding::PhaseTransitionFn phaseTransitionFn);

    bool _shouldValidateTransitions() const;

    CoordinatorTransitionFacts _gatherTransitionFacts() const;

    /**
     * Checks that the proposed transition is allowed. Reports violations as tripwire assertions,
     * throwing only on edges where the failure is routed to an abort.
     */
    void _validatePreTransition(const ReshardingCoordinatorDocument& before,
                                const ReshardingCoordinatorDocument& proposed,
                                const CoordinatorTransitionFacts& facts) const;

    /**
     * Runs _validatePreTransition with freshly gathered facts when validations are enabled.
     */
    void _validatePreTransitionIfEnabled(const ReshardingCoordinatorDocument& before,
                                         const ReshardingCoordinatorDocument& proposed) const;

    /**
     * Reports a post-transition violation as a tripwire assertion. Throws only on edges where the
     * failure is routed to an abort.
     */
    static void _reportPostTransitionViolation(CoordinatorStateEnum to, const Status& status);

    /**
     * Validates what a committed transition wrote. A no-op when validations are disabled. Skips
     * validation with a warning if the catalog cannot be read back.
     */
    void _validatePostTransition(OperationContext* opCtx,
                                 const ReshardingCoordinatorDocument& before,
                                 const ReshardingCoordinatorDocument& proposed,
                                 CoordinatorTransitionFacts facts = {}) const;

    /**
     * Validates the exit transition after the cleanup util has committed its own transaction.
     */
    void _validateCommittedExit(OperationContext* opCtx,
                                const boost::optional<ReshardingCoordinatorDocument>& before,
                                const ReshardingCoordinatorDocument& after) const;

    /**
     * Wraps a phase transition so its in-transaction result is validated against the document
     * read in the same transaction, before commit. A no-op when validations are disabled. When
     * validation is enabled, `proposedOut` receives the document the transaction wrote.
     */
    resharding::PhaseTransitionFn _withPreTransitionCheck(
        resharding::PhaseTransitionFn phaseTransitionFn,
        boost::optional<ReshardingCoordinatorDocument>* proposedOut = nullptr);

    /**
     * Tears down the resharding coordinator: re-enables migrations, releases the internal session,
     * then removes or quiesces the coordinator document and resharding fields. The whole sequence
     * is retried until it succeeds or the coordinator steps down.
     */
    ExecutorFuture<void> _cleanupCoordinator(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        boost::optional<Status> abortReason = boost::none);

    /**
     * Sends '_shardsvrReshardDonorInitialize' to all donor shards.
     */
    void _initializeAllDonors(const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Sends '_shardsvrReshardRecipientInitialize' to all recipient shards.
     */
    void _initializeAllRecipients(const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Sends '_shardsvrReshardRecipientClone' to all recipient shards.
     */
    void _tellAllRecipientsToClone(const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Sends '_shardsvrReshardDonorRecipientsFinishedCloning' to all donor shards.
     */
    void _notifyDonorsCloningComplete(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Sends '_shardsvrReshardDonorCriticalSectionStarted' to all donor shards.
     */
    void _notifyDonorsCriticalSectionStarted(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * If verification is enabled, sends '_shardsvrReshardingDonorStartChangeStreamsMonitor' to all
     * donor shards.
     */
    void _tellAllDonorsToStartChangeStreamsMonitor(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Sends '_shardsvrReshardRecipientCriticalSectionStarted' to all recipient shards.
     */
    void _tellAllRecipientsCriticalSectionStarted(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Sends '_shardsvrCommitReshardCollection' to all participant shards.
     */
    void _tellAllParticipantsToCommit(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor);

    /**
     * Sends '_shardsvrAbortReshardCollection' to all participant shards.
     */
    void _tellAllParticipantsToAbort(const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
                                     bool isUserAborted);

    /**
     * If verification is enabled and the collector has not already been launched, creates and
     * launches the donor post-cloning delta collector.
     */
    void _launchDonorPostCloningDeltaCollector(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        std::shared_ptr<otel::TelemetryContext> telemetryCtx);

    /**
     * When the new verification flow is enabled, pre-launches async commands to all recipients to
     * wait for their change-stream monitors and stores the results in _recipientDeltaFuture, so
     * that network time overlaps with waiting for recipients to reach strict consistency.
     */
    void _launchRecipientDeltaCollector(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        std::shared_ptr<otel::TelemetryContext> telemetryCtx);

    /**
     * Best effort attempt to update the chunk imbalance metrics.
     */
    void _updateChunkImbalanceMetrics(const NamespaceString& nss);

    /**
     * When called with Status::OK(), the coordinator will eventually enter the critical section.
     *
     * When called with an error Status, the coordinator will never enter the critical section.
     */
    void _fulfillOkayToEnterCritical(Status status);

    /**
     * Print a log containing the information of this resharding operation.
     */
    void _logStatsOnCompletion(bool success);

    /**
     * Builds a BSON sub-object summarising the cloning and final-collection validation outcomes,
     * derived from persisted shard-entry fields.
     */
    BSONObj _buildValidationStats() const;

    /**
     * Returns the identity of the shard ID in charge of generating the pre-post commit control
     * events for change stream readers.
     */
    const ShardId& _getChangeStreamNotifierShardId() const;

    /**
     * If the resharding operation has been aborted, override the given status with the abort
     * reason.
     */
    Status _getEffectiveStatus(Status status) const;

    /**
     * Creates a new span with the resharding UUID set as an attribute.
     */
    otel::traces::Span _startSpan(std::shared_ptr<otel::TelemetryContext> telemetryCtx,
                                  otel::traces::SpanName spanName);

    // OperationSessionPersistence functions.
    boost::optional<OperationSessionInfo> readSession(OperationContext* opCtx) const override;
    void writeSession(OperationContext* opCtx,
                      const boost::optional<OperationSessionInfo>& osi) override;

    // Returns the next OSI (acquiring a session or incrementing txnNumber).
    // Call before dispatching each remote-command.
    OperationSessionInfo _getNewSession(OperationContext* opCtx);

    // Returns the session to the pool. Called during coordinator cleanup.
    void _releaseSession(OperationContext* opCtx);

    // The unique key for a given resharding operation. InstanceID is an alias for BSONObj. The
    // value of this is the UUID that will be used as the collection UUID for the new sharded
    // collection. The object looks like: {_id: 'reshardingUUID'}
    const repl::PrimaryOnlyService::InstanceID _id;

    // The primary-only service instance corresponding to the coordinator instance. Not owned.
    ReshardingCoordinatorService* const _coordinatorService;

    ServiceContext* _serviceContext;

    std::shared_ptr<ReshardingMetrics> _metrics;

    // The in-memory representation of the immutable portion of the document in
    // config.reshardingOperations.
    const CommonReshardingMetadata _metadata;

    // Cached copy of _metadata's ForwardableOperationMetadata with cross-shard propagation enabled.
    const boost::optional<ForwardableOperationMetadata> _forwardableOpMetadata;

    // Observes writes that indicate state changes for this resharding operation and notifies
    // 'this' when all donors/recipients have entered some state so that 'this' can transition
    // states.
    std::shared_ptr<ReshardingCoordinatorObserver> _reshardingCoordinatorObserver;

    // The updated coordinator state document.
    ReshardingCoordinatorDocument _coordinatorDoc;
    resharding::ReshardingCoordinatorDao _coordinatorDao;

    // Holds the cancellation tokens relevant to the ReshardingCoordinator.
    std::unique_ptr<CoordinatorCancellationTokenHolder> _ctHolder;

    // ThreadPool used by CancelableOperationContext.
    // CancelableOperationContext must have a thread that is always available to it to mark its
    // opCtx as killed when the cancelToken has been cancelled.
    const std::shared_ptr<ThreadPool> _markKilledExecutor;
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> _cancelableOpCtxFactory;

    /**
     * Must be locked while the `_canEnterCritical` promise is being fulfilled.
     */
    mutable std::mutex _fulfillmentMutex;

    /**
     * Must be locked while the _abortRequest is being set.
     */
    mutable std::mutex _abortRequestMutex;

    /**
     * Coordinator does not enter the critical section until this is fulfilled.
     * Can be set by "commitReshardCollection" command or by metrics determining
     * that it's okay to proceed.
     */
    SharedPromise<void> _canEnterCritical;

    // Promise that is fulfilled when coordinator doc has been written.
    SharedPromise<void> _coordinatorDocWrittenPromise;

    // Promise that is fulfilled when the chain of work kicked off by run() has completed.
    SharedPromise<void> _completionPromise;

    // Promise that is fulfilled when the quiesce period is finished
    SharedPromise<void> _quiescePeriodFinishedPromise;

    // Callback handle for scheduled work to handle critical section timeout.
    boost::optional<executor::TaskExecutor::CallbackHandle> _criticalSectionTimeoutCbHandle;

    SharedSemiFuture<void> _commitMonitorQuiesced;
    std::shared_ptr<resharding::CoordinatorCommitMonitor> _commitMonitor;

    std::shared_ptr<ReshardingDonorPostCloningDeltaCollector> _donorDeltaCollector;
    boost::optional<SharedSemiFuture<std::map<ShardId, int64_t>>> _donorDeltaFuture;
    std::shared_ptr<ReshardingRecipientPostCloningDeltaCollector> _recipientDeltaCollector;
    boost::optional<SharedSemiFuture<std::map<ShardId, int64_t>>> _recipientDeltaFuture;

    boost::optional<SharedSemiFuture<std::map<ShardId, int64_t>>> _fetchNumDocumentsToCopyFuture;

    std::shared_ptr<ReshardingCoordinatorExternalState> _reshardingCoordinatorExternalState;

    // Used to catch the case when an abort() is called but the cancellation source (_ctHolder) has
    // not been initialized.
    boost::optional<AbortRequest> _abortRequest;

    // If we recovered a completed resharding coordinator (quiesced) on failover, the
    // resharding status when it actually ran.
    boost::optional<Status> _originalReshardingStatus;

    OperationSessionTracker _sessionTracker;

    const bool _isRecovery;
    const bool _isRecoveryInQuiesce;
};

}  // namespace mongo
