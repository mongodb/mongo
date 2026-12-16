// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/generic_argument_util.h"
#include "mongo/db/global_catalog/ddl/drop_collection_if_uuid_not_matching_gen.h"
#include "mongo/db/global_catalog/ddl/notify_sharding_event_utils.h"
#include "mongo/db/global_catalog/ddl/sharding_catalog_manager.h"
#include "mongo/db/global_catalog/ddl/sharding_ddl_util.h"
#include "mongo/db/router_role/router_role.h"
#include "mongo/db/router_role/routing_cache/routing_information_cache.h"
#include "mongo/db/s/balancer/balance_stats.h"
#include "mongo/db/s/balancer/balancer_policy.h"
#include "mongo/db/s/resharding/resharding_coordinator.h"
#include "mongo/db/s/resharding/resharding_coordinator_command_util.h"
#include "mongo/db/s/resharding/resharding_coordinator_commit_monitor.h"
#include "mongo/db/s/resharding/resharding_coordinator_dao.h"
#include "mongo/db/s/resharding/resharding_coordinator_observer.h"
#include "mongo/db/s/resharding/resharding_coordinator_service.h"
#include "mongo/db/s/resharding/resharding_coordinator_service_external_state.h"
#include "mongo/db/s/resharding/resharding_coordinator_transition_validation.h"
#include "mongo/db/s/resharding/resharding_future_util.h"
#include "mongo/db/s/resharding/resharding_runtime_server_parameters_gen.h"
#include "mongo/db/s/resharding/resharding_util.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/db/sharding_environment/sharding_logging.h"
#include "mongo/db/topology/vector_clock/vector_clock.h"
#include "mongo/db/topology/vector_clock/vector_clock_mutable.h"
#include "mongo/db/version_context.h"
#include "mongo/otel/traces/span/span_names.h"
#include "mongo/otel/traces/telemetry_context_serialization.h"
#include "mongo/s/request_types/reshard_collection_gen.h"
#include "mongo/s/resharding/resharding_feature_flag_gen.h"
#include "mongo/util/modules.h"
#include "mongo/util/testing_proctor.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kResharding

/**
 * Compiling this file requires an extremely large amount of compiler memory
 * and time. Therefore, we compile it in smaller parts, and these parts are
 * selected by ifdefs.
 */

// If no part-specifying macro is defined, then nothing is hidden, so
// that code editors don't gray everything out.
#if !defined(RESHARDING_COORDINATOR_PART_0) && !defined(RESHARDING_COORDINATOR_PART_1) && \
    !defined(RESHARDING_COORDINATOR_PART_2) && !defined(RESHARDING_COORDINATOR_PART_3) && \
    !defined(RESHARDING_COORDINATOR_PART_4)
#define RESHARDING_COORDINATOR_PART_0
#define RESHARDING_COORDINATOR_PART_1
#define RESHARDING_COORDINATOR_PART_2
#define RESHARDING_COORDINATOR_PART_3
#define RESHARDING_COORDINATOR_PART_4
#endif

namespace mongo {
inline namespace resharding_coordinator_detail {

inline const Backoff kExponentialBackoff(Seconds(1), Milliseconds::max());

extern FailPoint reshardingPauseCoordinatorAfterPreparingToDonate;
extern FailPoint reshardingPauseCoordinatorBeforeInitializing;
extern FailPoint reshardingPauseCoordinatorBeforeCloning;
extern FailPoint reshardingPauseCoordinatorBeforeApplying;
extern FailPoint reshardingPauseCoordinatorBeforeBlockingWrites;
extern FailPoint reshardingPauseCoordinatorBeforeDecisionPersisted;
extern FailPoint reshardingPauseBeforeTellingParticipantsToCommit;
extern FailPoint reshardingPauseCoordinatorBeforeRemovingStateDoc;
extern FailPoint reshardingPauseCoordinatorBeforeCompletion;
extern FailPoint reshardingPauseCoordinatorBeforeStartingErrorFlow;
extern FailPoint reshardingPauseCoordinatorBeforePersistingStateTransition;
extern FailPoint reshardingPerformValidationAfterApplying;
extern FailPoint pauseBeforeTellDonorToRefresh;
extern FailPoint pauseAfterInsertCoordinatorDoc;
extern FailPoint pauseAfterStoppingActiveMigrations;
extern FailPoint pauseBeforeCTHolderInitialization;
extern FailPoint pauseAfterEngagingCriticalSection;
extern FailPoint reshardingPauseBeforeTellingRecipientsToClone;
extern FailPoint reshardingCoordinatorCorruptDocBeforeValidation;

// These failpoints are declared in all parts, but only defined in part 0.
#ifdef RESHARDING_COORDINATOR_PART_0
MONGO_FAIL_POINT_DEFINE(reshardingPauseCoordinatorAfterPreparingToDonate);
MONGO_FAIL_POINT_DEFINE(reshardingPauseCoordinatorBeforeInitializing);
MONGO_FAIL_POINT_DEFINE(reshardingPauseCoordinatorBeforeCloning);
MONGO_FAIL_POINT_DEFINE(reshardingPauseCoordinatorBeforeApplying);
MONGO_FAIL_POINT_DEFINE(reshardingPauseCoordinatorBeforeBlockingWrites);
MONGO_FAIL_POINT_DEFINE(reshardingPauseCoordinatorBeforeDecisionPersisted);
MONGO_FAIL_POINT_DEFINE(reshardingPauseBeforeTellingParticipantsToCommit);
MONGO_FAIL_POINT_DEFINE(reshardingPauseCoordinatorBeforeRemovingStateDoc);
MONGO_FAIL_POINT_DEFINE(reshardingPauseCoordinatorBeforeCompletion);
MONGO_FAIL_POINT_DEFINE(reshardingPauseCoordinatorBeforeStartingErrorFlow);
MONGO_FAIL_POINT_DEFINE(reshardingPauseCoordinatorBeforePersistingStateTransition);
MONGO_FAIL_POINT_DEFINE(pauseBeforeTellDonorToRefresh);
MONGO_FAIL_POINT_DEFINE(pauseAfterInsertCoordinatorDoc);
MONGO_FAIL_POINT_DEFINE(pauseAfterStoppingActiveMigrations);
MONGO_FAIL_POINT_DEFINE(pauseBeforeCTHolderInitialization);
MONGO_FAIL_POINT_DEFINE(pauseAfterEngagingCriticalSection);
MONGO_FAIL_POINT_DEFINE(reshardingPauseBeforeTellingRecipientsToClone);
MONGO_FAIL_POINT_DEFINE(reshardingCoordinatorCorruptDocBeforeValidation);
#endif  // RESHARDING_COORDINATOR_PART_0

}  // namespace resharding_coordinator_detail

#ifdef RESHARDING_COORDINATOR_PART_0

void CoordinatorCancellationTokenHolder::abort(Status reason) {
    std::unique_lock wLock(_abortMutex);
    if (_abortReason) {
        if (_abortReason != reason) {
            LOGV2_WARNING(11400501,
                          "ReshardingCoordinator aborted multiple times with different "
                          "reasons. Keeping the original reason.",
                          "originalReason"_attr = _abortReason->toString(),
                          "newReason"_attr = reason.toString());
        }
        tassert(11400503,
                "Found an abort reason but the abort token has not been canceled",
                _abortSource.token().isCanceled());
        return;
    }
    _abortReason.emplace(reason);
    _abortSource.cancel();
}

boost::optional<Status> CoordinatorCancellationTokenHolder::getAbortReason() const {
    std::shared_lock rLock(_abortMutex);
    return _abortReason;
}

ReshardingCoordinator::ReshardingCoordinator(
    ReshardingCoordinatorService* coordinatorService,
    const ReshardingCoordinatorDocument& coordinatorDoc,
    std::shared_ptr<ReshardingCoordinatorExternalState> externalState,
    ServiceContext* serviceContext)
    : repl::PrimaryOnlyService::TypedInstance<ReshardingCoordinator>(),
      _id(BSON("_id" << coordinatorDoc.getReshardingUUID())),
      _coordinatorService(coordinatorService),
      _serviceContext(serviceContext),
      _metrics{ReshardingMetrics::initializeFrom(coordinatorDoc, _serviceContext)},
      _metadata(coordinatorDoc.getCommonReshardingMetadata()),
      _forwardableOpMetadata(
          _metadata.getForwardableOpMetadata().map([](const ForwardableOperationMetadata& f) {
              return f.withVersionContextPropagation_UNSAFE();
          })),
      _coordinatorDoc(coordinatorDoc),
      _coordinatorDao(resharding::ReshardingCoordinatorDao(coordinatorDoc.getReshardingUUID())),
      _markKilledExecutor{resharding::makeThreadPoolForMarkKilledExecutor(
          "ReshardingCoordinatorCancelableOpCtxPool")},
      _reshardingCoordinatorExternalState(externalState),
      _sessionTracker(this),
      _isRecovery(coordinatorDoc.getState() > CoordinatorStateEnum::kUnused),
      _isRecoveryInQuiesce(coordinatorDoc.getState() == CoordinatorStateEnum::kQuiesced) {
    _reshardingCoordinatorObserver = std::make_shared<ReshardingCoordinatorObserver>();

    // If the coordinator is recovering from step-up, make sure to properly initialize the
    // promises to reflect the latest state of this resharding operation.
    if (coordinatorDoc.getState() > CoordinatorStateEnum::kInitializing) {
        _reshardingCoordinatorObserver->onReshardingParticipantTransition(coordinatorDoc);
    }

    /*
     * _originalReshardingStatus is used to return the final status of the operation
     * if set. If we are in the quiesced state here, it means we completed the
     * resharding operation on a different primary and failed over. Since we
     * completed the operation previously we do not want to report a failure status
     * from aborting (if _originalReshardingStatus is empty). Explicitly set the
     * previous status to Status:OK() unless we actually had an abort reason from
     * before the failover.
     *
     * If we are in the aborting state, we do want to preserve the original abort reason
     * to report in the final status.
     */
    if (coordinatorDoc.getAbortReason()) {
        invariant(coordinatorDoc.getState() == CoordinatorStateEnum::kQuiesced ||
                  coordinatorDoc.getState() == CoordinatorStateEnum::kAborting);
        _originalReshardingStatus.emplace(resharding::getStatusFromAbortReason(coordinatorDoc));
    } else if (coordinatorDoc.getState() == CoordinatorStateEnum::kQuiesced) {
        _originalReshardingStatus.emplace(Status::OK());
    }

    _metrics->onStateTransition(boost::none, coordinatorDoc.getState());
}

void ReshardingCoordinator::_installCoordinatorDoc(const ReshardingCoordinatorDocument& doc) {
    invariant(doc.getReshardingUUID() == _coordinatorDoc.getReshardingUUID());
    _coordinatorDoc = doc;
}

void ReshardingCoordinator::installCoordinatorDocOnStateTransition(
    OperationContext* opCtx, const ReshardingCoordinatorDocument& doc) {
    const auto previousState = _coordinatorDoc.getState();

    _installCoordinatorDoc(doc);

    BSONObjBuilder bob;
    bob.append("newState", idl::serialize(_coordinatorDoc.getState()));
    bob.append("oldState", idl::serialize(previousState));
    bob.append("namespace",
               NamespaceStringUtil::serialize(_coordinatorDoc.getSourceNss(),
                                              SerializationContext::stateDefault()));
    bob.append("collectionUUID", _coordinatorDoc.getSourceUUID().toString());
    bob.append("reshardingUUID", _coordinatorDoc.getReshardingUUID().toString());

    LOGV2_INFO(5343001,
               "Transitioned resharding coordinator state",
               "newState"_attr = idl::serialize(_coordinatorDoc.getState()),
               "oldState"_attr = idl::serialize(previousState),
               logAttrs(_coordinatorDoc.getSourceNss()),
               "collectionUUID"_attr = _coordinatorDoc.getSourceUUID(),
               "reshardingUUID"_attr = _coordinatorDoc.getReshardingUUID());

    _metrics->onStateTransition(previousState, _coordinatorDoc.getState());

    ShardingLogging::get(opCtx)->logChange(opCtx,
                                           "resharding.coordinator.transition",
                                           _coordinatorDoc.getSourceNss(),
                                           bob.obj(),
                                           resharding::kMajorityWriteConcern);
}

boost::optional<OperationSessionInfo> ReshardingCoordinator::readSession(OperationContext*) const {
    const auto& session = _coordinatorDoc.getSession();
    if (!session) {
        return boost::none;
    }

    OperationSessionInfo osi;
    osi.setSessionId(session->getLsid());
    osi.setTxnNumber(session->getTxnNumber());
    return osi;
}

void ReshardingCoordinator::writeSession(OperationContext* opCtx,
                                         const boost::optional<OperationSessionInfo>& osi) {
    boost::optional<CoordinatorSession> session;
    if (osi) {
        session.emplace(*osi->getSessionId(), *osi->getTxnNumber());
    }
    auto updatedDoc = _coordinatorDao.updateSession(opCtx, session);
    resharding::waitForMajority(opCtx, _ctHolder->getStepdownToken()).get(opCtx);
    _installCoordinatorDoc(updatedDoc);
}

OperationSessionInfo ReshardingCoordinator::_getNewSession(OperationContext* opCtx) {
    return _sessionTracker.getNextSession(opCtx);
}

void ReshardingCoordinator::_releaseSession(OperationContext* opCtx) {
    _sessionTracker.releaseSession(opCtx);
}
#endif  // RESHARDING_COORDINATOR_PART_0

inline namespace resharding_coordinator_detail {
// Declared in all parts and defined in part 0.
void markCompleted(const Status& status, ReshardingMetrics* metrics);
#ifdef RESHARDING_COORDINATOR_PART_0
void markCompleted(const Status& status, ReshardingMetrics* metrics) {
    if (status.isOK()) {
        metrics->onSuccess();
    } else if (status == ErrorCodes::ReshardCollectionAborted) {
        metrics->onCanceled();
    } else {
        metrics->onFailure();
    }
}
#endif  // RESHARDING_COORDINATOR_PART_0
}  // namespace resharding_coordinator_detail

#ifdef RESHARDING_COORDINATOR_PART_1

CancelableOperationContext ReshardingCoordinator::_makeOperationContext() const {
    return resharding::makeReshardingOperationContext(*_cancelableOpCtxFactory,
                                                      _coordinatorDoc.getState() >=
                                                          CoordinatorStateEnum::kBlockingWrites,
                                                      _forwardableOpMetadata);
}

Status ReshardingCoordinator::_getEffectiveStatus(Status status) const {
    if (auto abortReason = _ctHolder->getAbortReason()) {
        // The resharding operation has been aborted, so override the given status with a resharding
        // abort error.
        return *abortReason;
    }
    return status;
}

void ReshardingCoordinator::_installCoordinatorDocFromCatalog() {
    const HierarchicalCancelableOperationContextFactory opCtxFactory(_ctHolder->getStepdownToken(),
                                                                     _markKilledExecutor);
    auto diskDoc = resharding::getCoordinatorDoc(
        opCtxFactory, _forwardableOpMetadata, _coordinatorDoc.getReshardingUUID());
    auto installOpCtx = resharding::makeReshardingOperationContext(
        opCtxFactory,
        diskDoc.getState() >= CoordinatorStateEnum::kBlockingWrites,
        _forwardableOpMetadata);
    installCoordinatorDocOnStateTransition(installOpCtx.get(), std::move(diskDoc));
}

ExecutorFuture<void> ReshardingCoordinator::_tellAllParticipantsReshardingStarted(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    if (_coordinatorDoc.getState() > CoordinatorStateEnum::kPreparingToDonate) {
        return ExecutorFuture<void>(**executor, Status::OK());
    }

    return resharding::WithAutomaticRetry([this, executor] {
               return ExecutorFuture<void>(**executor)
                   .then([this] {
                       // Ensure the flushes to create participant state machines don't get
                       // interrupted upon abort.
                       _cancelableOpCtxFactory =
                           std::make_shared<HierarchicalCancelableOperationContextFactory>(
                               _ctHolder->getStepdownToken(), _markKilledExecutor);
                   })
                   .then([this] {
                       return resharding::waitForMajority(_ctHolder->getStepdownToken(),
                                                          *_cancelableOpCtxFactory);
                   })
                   .then([this, executor]() {
                       pauseBeforeTellDonorToRefresh.pauseWhileSet();
                       _initializeAllDonors(executor);
                   })
                   .then([this, executor] { _initializeAllRecipients(executor); })
                   .onCompletion([this](Status status) {
                       // Swap back to using operation contexts canceled upon abort until ready to
                       // persist the decision or unrecoverable error.
                       _cancelableOpCtxFactory =
                           std::make_shared<HierarchicalCancelableOperationContextFactory>(
                               _ctHolder->getAbortToken(), _markKilledExecutor);

                       return status;
                   });
           })
        .onTransientError([this](const Status& status) {
            _metrics->onCoordinatorRetry("_tellAllParticipantsReshardingStarted");
            LOGV2(5093702,
                  "Resharding coordinator encountered transient error while telling participants "
                  "to refresh",
                  "error"_attr = status);
        })
        .onUnrecoverableError([](const Status& status) {
            LOGV2(10494612,
                  "Resharding coordinator encountered unrecoverable error while telling "
                  "participants to refresh",
                  "error"_attr = status);
        })
        .runOn(**executor, _ctHolder->getStepdownToken());
}

void ReshardingCoordinator::_stopMigrations(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    if (_coordinatorDoc.getState() > CoordinatorStateEnum::kInitializing) {
        return;
    }

    // moveCollection applies to unsplittable collections that are not subject to migrations.
    auto provenance = _coordinatorDoc.getCommonReshardingMetadata().getProvenance();
    if (resharding::isMoveCollection(provenance)) {
        return;
    }

    // We must actively stop existing migrations and prevent new from starting to prevent
    // migrations from racing with resharding to acquire the critical section.
    auto opCtx = _makeOperationContext();
    _reshardingCoordinatorExternalState->stopMigrations(
        opCtx.get(),
        _coordinatorDoc.getSourceNss(),
        _coordinatorDoc.getSourceUUID(),
        _coordinatorDoc.getAuthoritativeMetadataAccessLevel(),
        [&] { return _getNewSession(opCtx.get()); });

    resharding::tellAllParticipantsToJoinMigrations(opCtx.get(),
                                                    _getNewSession(opCtx.get()),
                                                    _coordinatorDoc,
                                                    _ctHolder->getStepdownToken(),
                                                    executor);

    pauseAfterStoppingActiveMigrations.pauseWhileSet();
}

void ReshardingCoordinator::_resumeMigrations(OperationContext* opCtx) {
    // moveCollection applies to unsplittable collections that are not subject to migrations.
    auto provenance = _coordinatorDoc.getCommonReshardingMetadata().getProvenance();
    if (resharding::isMoveCollection(provenance)) {
        return;
    }

    _reshardingCoordinatorExternalState->resumeMigrations(
        opCtx,
        _coordinatorDoc.getSourceNss(),
        _coordinatorDoc.getAuthoritativeMetadataAccessLevel(),
        [&] { return _getNewSession(opCtx); });
}

ExecutorFuture<void> ReshardingCoordinator::_initializeCoordinator(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    return resharding::WithAutomaticRetry([this, executor] {
               return ExecutorFuture<void>(**executor)
                   .then([this] { _insertCoordDocAndChangeOrigCollEntry(); })
                   .then([this, executor] { _stopMigrations(executor); })
                   .then([this] { _calculateParticipantsAndChunksThenWriteToDisk(); })
                   .then([this, executor] {
                       // Advance the session txnNumber on all participant shards to invalidate
                       // stale OSI-stamped commands from the previous primary before re-sending
                       // them.
                       auto opCtx = _makeOperationContext();
                       if (_isRecovery) {
                           auto barrier =
                               _reshardingCoordinatorExternalState->buildCausalityBarrier(
                                   resharding::getAllParticipantShardIds(_coordinatorDoc),
                                   **executor,
                                   _ctHolder->getStepdownToken());
                           _sessionTracker.performCausalityBarrier(opCtx.get(), *barrier);
                       }
                   });
           })
        .onTransientError([this](const Status& status) {
            _metrics->onCoordinatorRetry("_initializeCoordinator");
            LOGV2(5093703,
                  "Resharding coordinator encountered transient error while initializing",
                  "error"_attr = status);
        })
        .onUnrecoverableError([](const Status& status) {
            LOGV2(10494613,
                  "Resharding coordinator encountered unrecoverable error while initializing",
                  "error"_attr = status);
        })
        .runOn(**executor, _ctHolder->getAbortToken())
        .onCompletion([this, executor](Status status) {
            if (_ctHolder->isSteppingOrShuttingDown()) {
                return ExecutorFuture<void>(**executor, status);
            }

            if (_coordinatorDoc.getState() != CoordinatorStateEnum::kPreparingToDonate) {
                return ExecutorFuture<void>(**executor, status);
            }

            // Regardless of error or non-error, guarantee that once the coordinator
            // completes its transition to kPreparingToDonate, participants are aware of
            // the resharding operation and their state machines are created.
            return _tellAllParticipantsReshardingStarted(executor);
        })
        .onError([this, executor](Status status) {
            {
                auto opCtx = _makeOperationContext();
                reshardingPauseCoordinatorBeforeStartingErrorFlow.pauseWhileSet(opCtx.get());
            }

            if (_ctHolder->isSteppingOrShuttingDown()) {
                return ExecutorFuture<void>(**executor, status);
            }

            status = _getEffectiveStatus(status);
            auto nss = _coordinatorDoc.getSourceNss();

            // If we have an original resharding status due to a failover occurring, we want to
            // log the original abort reason from before the failover in lieu of the generic
            // ReshardCollectionAborted status.
            LOGV2(4956903,
                  "Resharding failed",
                  logAttrs(nss),
                  "newShardKeyPattern"_attr = _coordinatorDoc.getReshardingKey(),
                  "error"_attr = _originalReshardingStatus ? *_originalReshardingStatus : status);

            // Allow abort to continue except when stepped down.
            _cancelableOpCtxFactory =
                std::make_shared<HierarchicalCancelableOperationContextFactory>(
                    _ctHolder->getStepdownToken(), _markKilledExecutor);

            // If we're already quiesced here it means we failed over and need to preserve the
            // original abort reason.
            if (_coordinatorDoc.getState() == CoordinatorStateEnum::kQuiesced) {
                markCompleted(*_originalReshardingStatus, _metrics.get());
                // We must return status here, not _originalReshardingStatus, because the latter
                // may be Status::OK() and not abort the future flow.
                return ExecutorFuture<void>(**executor, status);
            } else if (_coordinatorDoc.getState() < CoordinatorStateEnum::kPreparingToDonate) {
                return _onAbortCoordinatorOnly(executor, status);
            } else {
                return _onAbortCoordinatorAndParticipants(executor, status);
            }
        });
}

ExecutorFuture<ReshardingCoordinatorDocument> ReshardingCoordinator::_runUntilReadyToCommit(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    std::shared_ptr<otel::TelemetryContext> telemetryCtx) {
    return resharding::WithAutomaticRetry([this, executor, telemetryCtx = telemetryCtx->clone()]() {
               return ExecutorFuture<void>(**executor)
                   .then([this, executor, telemetryCtx = telemetryCtx->clone()]() {
                       auto span =
                           _startSpan(telemetryCtx,
                                      otel::traces::span_names::
                                          kReshardingCoordinatorAwaitAllDonorsReadyToDonate);
                       return _awaitAllDonorsReadyToDonate(executor);
                   })
                   .then([this, executor, telemetryCtx = telemetryCtx->clone()]() {
                       if (_coordinatorDoc.getState() == CoordinatorStateEnum::kCloning) {
                           auto span =
                               _startSpan(telemetryCtx,
                                          otel::traces::span_names::
                                              kReshardingCoordinatorAwaitAllRecipientsCloning);
                           _tellAllRecipientsToClone(executor);
                           _launchDonorValidations(executor, telemetryCtx);
                       }
                   })
                   .then([this, executor, telemetryCtx = telemetryCtx->clone()]() {
                       auto span =
                           _startSpan(telemetryCtx,
                                      otel::traces::span_names::
                                          kReshardingCoordinatorAwaitAllRecipientsFinishedCloning);
                       return _awaitAllRecipientsFinishedCloning(executor);
                   })
                   .then([this, executor, telemetryCtx = telemetryCtx->clone()]() {
                       if (_coordinatorDoc.getState() == CoordinatorStateEnum::kApplying) {
                           auto span =
                               _startSpan(telemetryCtx,
                                          otel::traces::span_names::
                                              kReshardingCoordinatorNotifyDonorsCloningComplete);
                           _notifyDonorsCloningComplete(executor);
                       }
                   })
                   .then([this, executor, telemetryCtx = telemetryCtx->clone()]() {
                       auto span =
                           _startSpan(telemetryCtx,
                                      otel::traces::span_names::
                                          kReshardingCoordinatorAwaitAllRecipientsFinishedApplying);
                       return _awaitAllRecipientsFinishedApplying(executor);
                   })
                   .then([this, executor, telemetryCtx = telemetryCtx->clone()]() {
                       if (_coordinatorDoc.getState() == CoordinatorStateEnum::kBlockingWrites) {
                           auto span = _startSpan(
                               telemetryCtx,
                               otel::traces::span_names::
                                   kReshardingCoordinatorTellAllParticipantsReshardingReadyToCommit);
                           _notifyDonorsCriticalSectionStarted(executor);
                           _tellAllRecipientsCriticalSectionStarted(executor);
                       }
                   })
                   .then([this, executor, telemetryCtx = telemetryCtx->clone()]() {
                       _launchDonorPostCloningDeltaCollector(executor, telemetryCtx->clone());
                       _launchRecipientDeltaCollector(executor, telemetryCtx->clone());
                   })
                   .then([this, executor, telemetryCtx = telemetryCtx->clone()]() {
                       auto span = _startSpan(
                           telemetryCtx,
                           otel::traces::span_names::
                               kReshardingCoordinatorAwaitAllRecipientsInStrictConsistency);
                       return _awaitAllRecipientsInStrictConsistency(executor);
                   })
                   .then(
                       [this, executor](ReshardingCoordinatorDocument coordinatorDocChangedOnDisk) {
                           return _verifyFinalCollection(executor,
                                                         std::move(coordinatorDocChangedOnDisk));
                       })
                   .then([this](ReshardingCoordinatorDocument coordinatorDocChangedOnDisk) {
                       const auto currentFCV =
                           serverGlobalParams.featureCompatibility.acquireFCVSnapshot();
                       // TODO SERVER-132341: Convert to tassert.
                       uassert(
                           13222300,
                           fmt::format(
                               "Feature compatibility version is no longer the same version that "
                               "resharding started with, startingFCV: {}, currentFCV: {}",
                               resharding::getStartingFCVString(_metadata),
                               multiversion::toString(currentFCV.getVersion())),
                           resharding::isFCVTheSame(_metadata, currentFCV.getVersion()));
                       return coordinatorDocChangedOnDisk;
                   });
           })
        .onTransientError([this](const Status& status) {
            _metrics->onCoordinatorRetry("_runUntilReadyToCommit");
            LOGV2(5093704,
                  "Resharding coordinator encountered transient error",
                  "error"_attr = status);
        })
        .onUnrecoverableError([](const Status& status) {})
        .runOn(**executor, _ctHolder->getAbortToken())
        .onCompletion([this](auto passthroughFuture) {
            _cancelableOpCtxFactory =
                std::make_shared<HierarchicalCancelableOperationContextFactory>(
                    _ctHolder->getStepdownToken(), _markKilledExecutor);
            return passthroughFuture;
        })
        .onError([this, executor](Status status) -> ExecutorFuture<ReshardingCoordinatorDocument> {
            {
                auto opCtx = _makeOperationContext();
                reshardingPauseCoordinatorBeforeStartingErrorFlow.pauseWhileSet(opCtx.get());
            }

            if (_ctHolder->isSteppingOrShuttingDown()) {
                return ExecutorFuture<ReshardingCoordinatorDocument>(**executor, status);
            }

            status = _getEffectiveStatus(status);
            auto nss = _coordinatorDoc.getSourceNss();
            LOGV2(4956902,
                  "Resharding failed",
                  logAttrs(nss),
                  "newShardKeyPattern"_attr = _coordinatorDoc.getReshardingKey(),
                  "error"_attr = status);

            invariant(_coordinatorDoc.getState() >= CoordinatorStateEnum::kPreparingToDonate);

            return _onAbortCoordinatorAndParticipants(executor, status)
                .onCompletion([](Status status) {
                    return StatusWith<ReshardingCoordinatorDocument>(status);
                });
        });
}

ExecutorFuture<void> ReshardingCoordinator::_commitAndFinishReshardOperation(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    const ReshardingCoordinatorDocument& updatedCoordinatorDoc) {
    return resharding::WithAutomaticRetry([this, executor, updatedCoordinatorDoc] {
               return ExecutorFuture<void>(**executor)
                   .then([this, executor] {
                       auto opCtx = _makeOperationContext();
                       if (resharding::isEnabledWithPinnedVersion(
                               _forwardableOpMetadata,
                               feature_flags::gFeatureFlagChangeStreamPreciseShardTargeting)) {
                           // V2 change stream readers expect to see an op entry concerning the
                           // commit before this materializes into the global catalog (multiple
                           // copies of this event notification are acceptable).
                           _generateCommitNotificationForChangeStreams(
                               opCtx.get(),
                               executor,
                               ChangeStreamCommitNotificationMode::BeforeWriteOnCatalog);
                           // Change stream readers also require that the metadata about the
                           // resharded collection gets later persisted on the global catalog
                           // with a timestamp that is strictly bigger than the cluster time
                           // of this notification.
                           // Bump the related vector clock element to enforce the constraint.
                           VectorClockMutable::get(opCtx.get())->tickClusterTime(1);
                       }
                   })
                   .then(
                       [this, executor, updatedCoordinatorDoc] { _commit(updatedCoordinatorDoc); });
           })
        .onTransientError([this](const Status& status) {
            _metrics->onCoordinatorRetry("_commitAndFinishReshardOperation");
            LOGV2(7698801,
                  "Resharding coordinator encountered transient error while committing",
                  "error"_attr = status);
        })
        .onUnrecoverableError([](const Status& status) {
            LOGV2(10494614,
                  "Resharding coordinator encountered unrecoverable error while committing",
                  "error"_attr = status);
        })
        .runOn(**executor, _ctHolder->getStepdownToken())
        .onError([this, executor](Status status) {
            // Both errors are raised before the decision is persisted, so the operation has not
            // passed the point of no return and can still abort.
            if (status == ErrorCodes::TransactionTooLargeForCache ||
                status == ErrorCodes::ReshardingPreconditionFailure) {
                return _onAbortCoordinatorAndParticipants(executor, status);
            }
            return ExecutorFuture<void>(**executor, status);
        })
        .then([this, executor, updatedCoordinatorDoc] {
            return resharding::WithAutomaticRetry([this, executor, updatedCoordinatorDoc] {
                       // If the coordinator doc was already removed by a previous
                       // attempt, the entire post-commit sequence already ran to completion.
                       // Short-circuit so that retries are idempotent.
                       {
                           auto opCtx = _makeOperationContext();
                           if (!resharding::tryGetCoordinatorDoc(
                                    opCtx.get(), _coordinatorDoc.getReshardingUUID())
                                    .has_value()) {
                               LOGV2(12498500,
                                     "Resharding coordinator document already removed; "
                                     "skipping post-commit retry",
                                     "reshardingUUID"_attr = _coordinatorDoc.getReshardingUUID());
                               return ExecutorFuture<void>(**executor);
                           }
                       }
                       return ExecutorFuture<void>(**executor)
                           .then([this] {
                               return resharding::waitForMajority(_ctHolder->getStepdownToken(),
                                                                  *_cancelableOpCtxFactory);
                           })
                           .thenRunOn(**executor)
                           .then([this, executor] {
                               auto opCtx = _makeOperationContext();
                               if (resharding::isEnabledWithPinnedVersion(
                                       _forwardableOpMetadata,
                                       feature_flags::
                                           gFeatureFlagChangeStreamPreciseShardTargeting)) {
                                   // V2 change stream readers expect to see an op entry concerning
                                   // on the placement change caused by the commit after this has
                                   // been majority written on the global catalog.
                                   _generatePlacementChangeNotificationForChangeStreams(opCtx.get(),
                                                                                        executor);
                               } else {
                                   // Legacy change stream readers are only able to consume
                                   // notifications concerning the commit once this has been
                                   // majority written on the global catalog.
                                   _generateCommitNotificationForChangeStreams(
                                       opCtx.get(),
                                       executor,
                                       ChangeStreamCommitNotificationMode::
                                           AfterWriteOnCatalogLegacy);
                               }
                           })
                           .then([this, executor] { _tellAllParticipantsToCommit(executor); })
                           .then([this] {
                               _updateChunkImbalanceMetrics(_coordinatorDoc.getSourceNss());
                           })
                           .then([this, updatedCoordinatorDoc] {
                               auto opCtx = _makeOperationContext();
                               resharding::removeChunkDocs(opCtx.get(),
                                                           updatedCoordinatorDoc.getSourceUUID());
                               return Status::OK();
                           })
                           .then([this, executor] {
                               return _awaitAllParticipantShardsDone(executor);
                           })
                           .then([this] {
                               _metrics->setEndFor(ReshardingMetrics::TimedPhase::kCriticalSection,
                                                   resharding::getCurrentTime());
                           });
                   })
                .onTransientError([this](const Status& status) {
                    _metrics->onCoordinatorRetry("_commitAndFinishReshardOperation");
                    LOGV2(5093705,
                          "Resharding coordinator encountered transient error while committing",
                          "error"_attr = status);
                })
                .onUnrecoverableError([](const Status& status) {
                    LOGV2(10494615,
                          "Resharding coordinator encountered unrecoverable error while "
                          "committing",
                          "error"_attr = status);
                })
                .runOn(**executor, _ctHolder->getStepdownToken())
                .onError([this, executor](Status status) {
                    {
                        auto opCtx = _makeOperationContext();
                        reshardingPauseCoordinatorBeforeStartingErrorFlow.pauseWhileSet(
                            opCtx.get());
                    }

                    if (_ctHolder->isSteppingOrShuttingDown()) {
                        return status;
                    }

                    LOGV2_FATAL(
                        5277000,
                        "Unrecoverable error past the point resharding was guaranteed to succeed",
                        "error"_attr = redact(status));
                });
        });
}

SemiFuture<void> ReshardingCoordinator::run(std::shared_ptr<executor::ScopedTaskExecutor> executor,
                                            const CancellationToken& stepdownToken) noexcept {
    getObserver()->reshardingCoordinatorRunCalled();
    pauseBeforeCTHolderInitialization.pauseWhileSet();

    auto telemetryCtx = _coordinatorDoc.getTelemetryContext()
        ? otel::traces::TelemetryContextSerializer::fromBSON(*_coordinatorDoc.getTelemetryContext())
        : otel::traces::Span::createTelemetryContext();

    auto span = _startSpan(telemetryCtx, otel::traces::span_names::kReshardingCoordinatorRun);

    auto abortRequest = [&] {
        std::lock_guard<std::mutex> lk(_abortRequestMutex);
        _ctHolder = std::make_unique<CoordinatorCancellationTokenHolder>(stepdownToken);
        return _abortRequest;
    }();

    _abortIfCoordinatorInAbortingOrQuiescingOrRequested(abortRequest);

    _markKilledExecutor->startup();
    _cancelableOpCtxFactory = std::make_shared<HierarchicalCancelableOperationContextFactory>(
        _ctHolder->getAbortToken(), _markKilledExecutor);

    return _isReshardingOpRedundant(executor)
        .thenRunOn(_coordinatorService->getInstanceCleanupExecutor())
        .onCompletion(
            [this, self = shared_from_this(), executor, telemetryCtx = telemetryCtx->clone()](
                StatusWith<bool> isOpRedundantSW) -> ExecutorFuture<void> {
                if (isOpRedundantSW.isOK() && isOpRedundantSW.getValue()) {
                    this->_coordinatorService->releaseInstance(this->_id,
                                                               isOpRedundantSW.getStatus());
                    _coordinatorDocWrittenPromise.emplaceValue();
                    _completionPromise.emplaceValue();
                    _reshardingCoordinatorObserver->fulfillPromisesBeforePersistingStateDoc();
                    return ExecutorFuture<void>(**executor, isOpRedundantSW.getStatus());
                } else if (!isOpRedundantSW.isOK()) {
                    this->_coordinatorService->releaseInstance(this->_id,
                                                               isOpRedundantSW.getStatus());
                    _coordinatorDocWrittenPromise.setError(isOpRedundantSW.getStatus());
                    _completionPromise.setError(isOpRedundantSW.getStatus());
                    _reshardingCoordinatorObserver->interrupt(isOpRedundantSW.getStatus());
                    return ExecutorFuture<void>(**executor, isOpRedundantSW.getStatus());
                }
                return _runReshardingOp(executor, std::move(telemetryCtx));
            })
        .onCompletion([this, self = shared_from_this(), executor](Status status) {
            _cancelableOpCtxFactory =
                std::make_shared<HierarchicalCancelableOperationContextFactory>(
                    _ctHolder->getStepdownToken(), _markKilledExecutor);
            // All that is left is waiting out the quiesce period, so give back this operation's
            // private executor and wait on the service's shared one. Otherwise every quiesced
            // operation would keep its own thread pool and network interface for the whole period.
            auto quiesceExecutor = _coordinatorService->releaseInstanceExecutor(executor);
            return _quiesce(quiesceExecutor, std::move(status));
        })
        .semi();
}

ExecutorFuture<void> ReshardingCoordinator::_quiesce(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor, Status status) {
    if (_coordinatorDoc.getState() == CoordinatorStateEnum::kQuiesced) {
        return (*executor)
            ->sleepUntil(*_coordinatorDoc.getQuiescePeriodEnd(), _ctHolder->getCancelQuiesceToken())
            .onCompletion([this, self = shared_from_this(), executor, status](Status sleepStatus) {
                LOGV2_DEBUG(7760405,
                            1,
                            "Resharding coordinator quiesce period done",
                            "reshardingUUID"_attr = _coordinatorDoc.getReshardingUUID());
                if (!_ctHolder->isSteppingOrShuttingDown()) {
                    auto opCtx = _makeOperationContext();
                    ReshardingCoordinatorDocument updatedCoordinatorDoc = _coordinatorDoc;
                    updatedCoordinatorDoc.setState(CoordinatorStateEnum::kDone);
                    _validatePreTransitionIfEnabled(_coordinatorDoc, updatedCoordinatorDoc);
                    resharding::executeMetadataChangesInTxn(
                        opCtx.get(),
                        [&updatedCoordinatorDoc](OperationContext* opCtx, TxnNumber txnNumber) {
                            resharding::writeToCoordinatorStateNss(
                                opCtx,
                                nullptr /* metrics have already been freed */
                                ,
                                updatedCoordinatorDoc,
                                txnNumber);
                        });
                    _validatePostTransition(opCtx.get(), _coordinatorDoc, updatedCoordinatorDoc);
                    LOGV2_DEBUG(7760406,
                                1,
                                "Resharding coordinator removed state doc after quiesce",
                                "reshardingUUID"_attr = _coordinatorDoc.getReshardingUUID());
                }
                return status;
            })
            .thenRunOn(_coordinatorService->getInstanceCleanupExecutor())
            .onCompletion([this, self = shared_from_this(), executor, status](Status deleteStatus) {
                _quiescePeriodFinishedPromise.emplaceValue();
                return status;
            });
    }
    // No quiesce period is required.
    _quiescePeriodFinishedPromise.emplaceValue();
    return ExecutorFuture<void>(**executor, status);
}

ExecutorFuture<void> ReshardingCoordinator::_runReshardingOp(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    std::shared_ptr<otel::TelemetryContext> telemetryCtx) {
    return _initializeCoordinator(executor)
        .then([this, executor, telemetryCtx = telemetryCtx->clone()]() mutable {
            auto span =
                _startSpan(telemetryCtx,
                           otel::traces::span_names::kReshardingCoordinatorRunUntilReadyToCommit);
            return _runUntilReadyToCommit(executor, std::move(telemetryCtx));
        })
        .then([this, executor, telemetryCtx = telemetryCtx->clone()](
                  const ReshardingCoordinatorDocument& updatedCoordinatorDoc) mutable {
            auto span = _startSpan(telemetryCtx,
                                   otel::traces::span_names::kReshardingCoordinatorCommitting);
            return _commitAndFinishReshardOperation(executor, updatedCoordinatorDoc);
        })
        .onCompletion([this, executor, telemetryCtx = telemetryCtx->clone()](
                          Status status) mutable {
            auto span = _startSpan(telemetryCtx,
                                   otel::traces::span_names::kReshardingCoordinatorAfterFinish);
            auto opCtx = _makeOperationContext();
            reshardingPauseCoordinatorBeforeCompletion.executeIf(
                [&](const BSONObj&) {
                    reshardingPauseCoordinatorBeforeCompletion.pauseWhileSetAndNotCanceled(
                        opCtx.get(), _ctHolder->getStepdownToken());
                },
                [&](const BSONObj& data) {
                    auto ns = data.getStringField("sourceNamespace");
                    return ns.empty() ? true
                                      : std::string{ns} ==
                            NamespaceStringUtil::serialize(_coordinatorDoc.getSourceNss(),
                                                           SerializationContext::stateDefault());
                });

            {
                auto lg = std::lock_guard(_fulfillmentMutex);
                // reportStatus is the status reported back to the caller, which may be
                // different than the status if we interrupted the future chain because the
                // resharding was already completed on a previous primary.
                auto reportStatus = _originalReshardingStatus.value_or(status);
                if (reportStatus.isOK()) {
                    _completionPromise.emplaceValue();

                    if (!_coordinatorDocWrittenPromise.getFuture().isReady()) {
                        _coordinatorDocWrittenPromise.emplaceValue();
                    }
                } else {
                    _completionPromise.setError(reportStatus);

                    if (!_coordinatorDocWrittenPromise.getFuture().isReady()) {
                        _coordinatorDocWrittenPromise.setError(reportStatus);
                    }
                }
            }

            if (_criticalSectionTimeoutCbHandle) {
                (*executor)->cancel(*_criticalSectionTimeoutCbHandle);
            }

            return status;
        })
        .thenRunOn(_coordinatorService->getInstanceCleanupExecutor())
        .onCompletion([this, telemetryCtx = telemetryCtx->clone()](Status outerStatus) mutable {
            auto span = _startSpan(
                telemetryCtx, otel::traces::span_names::kReshardingCoordinatorWaitForCommitMonitor);
            // Wait for the commit monitor to halt. We ignore any errors because the
            // ReshardingCoordinator instance is already exiting at this point.
            return _commitMonitorQuiesced
                .thenRunOn(_coordinatorService->getInstanceCleanupExecutor())
                .onCompletion([outerStatus](Status) { return outerStatus; });
        })
        .onCompletion([this](Status outerStatus) { return _drainBackgroundFutures(outerStatus); })
        .onCompletion([this, self = shared_from_this(), telemetryCtx = telemetryCtx->clone()](
                          Status status) mutable {
            auto span =
                _startSpan(telemetryCtx, otel::traces::span_names::kReshardingCoordinatorFinalize);
            _metrics->onStateTransition(_coordinatorDoc.getState(), boost::none);
            _logStatsOnCompletion(status.isOK());

            // Unregister metrics early so the cumulative metrics do not continue to track these
            // metrics for the lifetime of this state machine. We have future callbacks copy shared
            // pointers to this state machine that causes it to live longer than expected, and can
            // potentially overlap with a newer instance when stepping up.
            _metrics->deregisterMetrics();

            if (!status.isOK()) {
                {
                    auto lg = std::lock_guard(_fulfillmentMutex);
                    if (!_completionPromise.getFuture().isReady()) {
                        _completionPromise.setError(status);
                    }

                    if (!_coordinatorDocWrittenPromise.getFuture().isReady()) {
                        _coordinatorDocWrittenPromise.setError(status);
                    }
                }
                _reshardingCoordinatorObserver->interrupt(status);
            }
        });
}

ExecutorFuture<void> ReshardingCoordinator::_onAbortCoordinatorOnly(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor, const Status& status) {
    if (_coordinatorDoc.getState() == CoordinatorStateEnum::kUnused) {
        return ExecutorFuture<void>(**executor, status);
    }

    return ExecutorFuture<void>(**executor)
        .then([this, executor, status] {
            // Notify metrics as the operation is now complete for external observers.
            markCompleted(status, _metrics.get());

            // The temp collection's config.collections entry was never created, but chunks and
            // zones for the temp namespace may already have been written. Cleanup removes them.
            return _cleanupCoordinator(executor, status);
        })
        // Return back original status.
        .onCompletion([status](Status /*cleanupStatus*/) { return status; });
}

ExecutorFuture<void> ReshardingCoordinator::_onAbortCoordinatorAndParticipants(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor, const Status& status) {
    // Participants should never be waited upon to complete the abort if they were never made aware
    // of the resharding operation (the coordinator flushing its state change to
    // kPreparingToDonate).
    invariant(_coordinatorDoc.getState() >= CoordinatorStateEnum::kPreparingToDonate);

    return resharding::WithAutomaticRetry([this, executor, status] {
               return ExecutorFuture<void>(**executor)
                   .then([this, executor, status] {
                       if (_coordinatorDoc.getState() != CoordinatorStateEnum::kAborting) {
                           // The coordinator only transitions into kAborting if there are
                           // participants to wait on before transitioning to kDone.
                           _updateCoordinatorDocStateAndCatalogEntries(
                               [=, this](OperationContext* opCtx, TxnNumber txnNumber) {
                                   auto previousPhase = _coordinatorDao.getPhase(opCtx, txnNumber);
                                   auto now = resharding::getCurrentTime();
                                   auto updatedDocument = _coordinatorDao.transitionToAbortingPhase(
                                       opCtx, now, status, txnNumber);
                                   _metrics->setEndFor(previousPhase, now);
                                   return updatedDocument;
                               });
                       }
                   })
                   .then([this] {
                       return resharding::waitForMajority(_ctHolder->getStepdownToken(),
                                                          *_cancelableOpCtxFactory);
                   })
                   .thenRunOn(**executor)
                   .then([this, executor, status] {
                       _tellAllParticipantsToAbort(executor,
                                                   status == ErrorCodes::ReshardCollectionAborted);

                       // Wait for all participants to acknowledge the operation reached an
                       // unrecoverable error.
                       return _awaitAllParticipantShardsDone(executor);
                   });
           })
        .onTransientError([this](const Status& retryStatus) {
            _metrics->onCoordinatorRetry("_onAbortCoordinatorAndParticipants");
            LOGV2(5093707,
                  "Resharding coordinator encountered transient error while aborting all "
                  "participants",
                  "error"_attr = retryStatus);
        })
        .onUnrecoverableError([](const Status& retryStatus) {
            LOGV2(10494617,
                  "Resharding coordinator encountered unrecoverable error while aborting all "
                  "participants",
                  "error"_attr = retryStatus);
        })
        .runOn(**executor, _ctHolder->getStepdownToken())
        // Return back the original status.
        .then([status] { return status; });
}

void ReshardingCoordinator::abort(ReshardingCoordinator::AbortRequest abortRequest) {
    auto ctHolderInitialized = [&] {
        std::lock_guard<std::mutex> lk(_abortRequestMutex);
        _abortRequest.emplace(abortRequest);
        return !(_ctHolder == nullptr);
    }();

    if (ctHolderInitialized) {
        if (abortRequest.type == resharding::AbortType::kAbortSkipQuiesce)
            _ctHolder->cancelQuiescePeriod();
        _ctHolder->abort(abortRequest.reason);
    }
}

boost::optional<BSONObj> ReshardingCoordinator::reportForCurrentOp(
    MongoProcessInterface::CurrentOpConnectionsMode,
    MongoProcessInterface::CurrentOpSessionsMode) noexcept {
    auto obj = _metrics->reportForCurrentOp();
    BSONObjBuilder b(std::move(obj));
    try {
        b.append("versionContext", resharding::getVersionContext(_forwardableOpMetadata).toBSON());
    } catch (const DBException& ex) {
        LOGV2_DEBUG(13001303,
                    2,
                    "Failed to report versionContext in $currentOp",
                    "error"_attr = ex.toStatus());
    }
    return b.obj();
}

std::shared_ptr<ReshardingCoordinatorObserver> ReshardingCoordinator::getObserver() {
    return _reshardingCoordinatorObserver;
}

void ReshardingCoordinator::onOkayToEnterCritical() {
    _fulfillOkayToEnterCritical(Status::OK());
}

void ReshardingCoordinator::_fulfillOkayToEnterCritical(Status status) {
    auto lg = std::lock_guard(_fulfillmentMutex);
    if (_canEnterCritical.getFuture().isReady())
        return;

    if (status.isOK()) {
        LOGV2(5391601, "Marking resharding operation okay to enter critical section");
        _canEnterCritical.emplaceValue();
    } else {
        _canEnterCritical.setError(std::move(status));
    }
}

ExecutorFuture<bool> ReshardingCoordinator::_isReshardingOpRedundant(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    // We only check for redundancy when the resharding op first starts as it would be unsafe to
    // skip the remainder of the cleanup for the resharding operation if there was a primary
    // failover after the CoordinatorStateEnum::kCommitting state had been reached.
    if (_coordinatorDoc.getState() != CoordinatorStateEnum::kUnused) {
        return ExecutorFuture<bool>(**executor, false);
    }

    return resharding::WithAutomaticRetry([this, executor] {
               auto cancelableOpCtx = _makeOperationContext();
               auto opCtx = cancelableOpCtx.get();

               const auto cm = uassertStatusOK(
                   RoutingInformationCache::get(opCtx)->getCollectionPlacementInfoWithRefresh(
                       opCtx, _coordinatorDoc.getSourceNss()));

               uassert(ErrorCodes::NamespaceNotFound,
                       fmt::format("Expected collection '{}' to be tracked on cluster catalog",
                                   _coordinatorDoc.getSourceNss().toStringForErrorMsg()),
                       cm.hasRoutingTable());

               if (resharding::isMoveCollection(_metadata.getProvenance())) {
                   // Verify if the moveCollection is redundant by checking if the operation is
                   // attempting to move to the same shard.
                   std::set<ShardId> shardIdsSet;
                   cm.getAllShardIds(&shardIdsSet);
                   const auto toShard =
                       _coordinatorDoc.getShardDistribution().get().front().getShard();
                   return shardIdsSet.find(toShard) != shardIdsSet.end();
               } else if (_metadata.getProvenance() &&
                          _metadata.getProvenance().get() ==
                              ReshardingProvenanceEnum::kUnshardCollection) {
                   std::set<ShardId> shardIdsSet;
                   cm.getAllShardIds(&shardIdsSet);
                   const auto toShard =
                       _coordinatorDoc.getShardDistribution().get().front().getShard();

                   if (!cm.isSharded()) {
                       uassert(ErrorCodes::NamespaceNotSharded,
                               "Collection is already unsharded on a different shard. Use "
                               "moveCollection.",
                               shardIdsSet.find(toShard) != shardIdsSet.end());
                       return true;
                   }
                   return false;
               }

               const auto currentShardKey = cm.getShardKeyPattern().getKeyPattern();
               // Verify if there is any work to be done by the resharding operation by checking
               // if the existing shard key matches the desired new shard key.
               bool isOpRedundant = SimpleBSONObjComparator::kInstance.evaluate(
                   currentShardKey.toBSON() == _coordinatorDoc.getReshardingKey().toBSON());

               // If forceRedistribution is true, still do resharding.
               if (isOpRedundant && _coordinatorDoc.getForceRedistribution() &&
                   *_coordinatorDoc.getForceRedistribution()) {
                   return false;
               }

               // If this is not forced same-key resharding, set forceRedistribution to false so
               // we can identify forced same-key resharding by this field later.
               _coordinatorDoc.setForceRedistribution(false);
               return isOpRedundant;
           })
        .onTransientError([this](const StatusWith<bool>& status) {
            _metrics->onCoordinatorRetry("_isReshardingOpRedundant");
            LOGV2(7074600,
                  "Resharding coordinator encountered transient error refreshing routing info",
                  "error"_attr = status.getStatus());
        })
        .onUnrecoverableError([](const StatusWith<bool>& status) {
            LOGV2(10494618,
                  "Resharding coordinator encountered unrecoverable error refreshing routing info",
                  "error"_attr = status.getStatus());
        })
        .runOn(**executor, _ctHolder->getAbortToken())
        .onError(([this, executor](StatusWith<bool> status) {
            return ExecutorFuture<bool>(**executor, _getEffectiveStatus(status.getStatus()));
        }));
}

void ReshardingCoordinator::_abortIfCoordinatorInAbortingOrQuiescingOrRequested(
    const boost::optional<AbortRequest>& abortRequest) {
    if (_coordinatorDoc.getState() == CoordinatorStateEnum::kAborting) {
        auto abortReason = [&] {
            if (_coordinatorDoc.getAbortReason()) {
                return resharding::getStatusFromAbortReason(_coordinatorDoc);
            }
            auto msg = "The coordinator is in the 'aborting' state but there is no abort reason";
            if (TestingProctor::instance().isEnabled()) {
                tasserted(11400502, str::stream() << msg << ": " << _coordinatorDoc.toBSON());
            }
            return Status(ErrorCodes::ReshardCollectionMissingAbortReason, msg);
        }();
        _ctHolder->abort(abortReason);
    } else if (_coordinatorDoc.getState() == CoordinatorStateEnum::kQuiesced) {
        _ctHolder->abort(resharding::kQuiesceAbortReason);
        tassert(11400504,
                str::stream() << "Expected resharding to have committed or aborted since it is in "
                              << idl::serialize(_coordinatorDoc.getState()) << " state",
                _originalReshardingStatus.has_value());
    } else if (abortRequest) {
        _ctHolder->abort(abortRequest->reason);
    }
    // If there has been an abort request and it specifies skip quiescing, cancel the quiescing
    // regardless of whether the resharding operation has been committed or aborted with quiescing.
    if (abortRequest && abortRequest->type == resharding::AbortType::kAbortSkipQuiesce) {
        _ctHolder->cancelQuiescePeriod();
    }
}

void ReshardingCoordinator::_insertCoordDocAndChangeOrigCollEntry() {
    boost::optional<ReshardingCoordinatorDocument> postCheckBefore;
    if (_coordinatorDoc.getState() > CoordinatorStateEnum::kUnused) {
        if (!_coordinatorDocWrittenPromise.getFuture().isReady()) {
            _coordinatorDocWrittenPromise.emplaceValue();
        }
    } else {
        auto opCtx = _makeOperationContext();
        reshardingPauseCoordinatorBeforeInitializing.pauseWhileSetAndNotCanceled(
            opCtx.get(), _ctHolder->getStepdownToken());
        const auto before = _coordinatorDoc;
        auto updatedCoordinatorDoc = before;
        updatedCoordinatorDoc.setState(CoordinatorStateEnum::kInitializing);
        // Record the zone provenance: whether the request supplied zones, and whether the source
        // collection had pre-existing zone ranges.
        updatedCoordinatorDoc.setHasExplicitZones(before.getZones() && !before.getZones()->empty());
        updatedCoordinatorDoc.setHadPreExistingZones(
            resharding::sourceCollectionHasZones(opCtx.get(), before.getSourceNss()));

        _validatePreTransitionIfEnabled(before, updatedCoordinatorDoc);
        resharding::insertCoordDocAndChangeOrigCollEntry(
            opCtx.get(), _metrics.get(), updatedCoordinatorDoc);
        installCoordinatorDocOnStateTransition(opCtx.get(), updatedCoordinatorDoc);

        _coordinatorDocWrittenPromise.emplaceValue();

        postCheckBefore = before;
    }

    const bool isSameKeyResharding =
        _coordinatorDoc.getForceRedistribution() && *_coordinatorDoc.getForceRedistribution();
    _metrics->setIsSameKeyResharding(isSameKeyResharding);
    _metrics->setZonesFlags(_coordinatorDoc.getHasExplicitZones().value_or(false),
                            _coordinatorDoc.getHadPreExistingZones().value_or(false));
    _metrics->onStarted();

    if (postCheckBefore) {
        auto opCtx = _makeOperationContext();
        _validatePostTransition(
            opCtx.get(), *postCheckBefore, _coordinatorDoc, _gatherTransitionFacts());
    }

    pauseAfterInsertCoordinatorDoc.pauseWhileSet();
}

void ReshardingCoordinator::_calculateParticipantsAndChunksThenWriteToDisk() {
    if (_coordinatorDoc.getState() > CoordinatorStateEnum::kInitializing) {
        return;
    }
    const auto before = _coordinatorDoc;
    CoordinatorTransitionFacts postFacts;
    boost::optional<ReshardingCoordinatorDocument> proposed;
    {
        auto opCtx = _makeOperationContext();
        auto provenance = _coordinatorDoc.getCommonReshardingMetadata().getProvenance();

        auto zones = resharding::selectZonesForParticipantShardsAndChunks(
            opCtx.get(),
            provenance,
            _coordinatorDoc.getZones(),
            _coordinatorDoc.getForceRedistribution() && *_coordinatorDoc.getForceRedistribution(),
            _coordinatorDoc.getSourceNss());
        postFacts.expectedTempZoneCount = static_cast<int64_t>(zones.size());

        auto shardsAndChunks =
            _reshardingCoordinatorExternalState->calculateParticipantShardsAndChunks(
                opCtx.get(), _coordinatorDoc, zones);

        // This is a best effort check to avoid dropping existing search indexes on the source
        // collection. There is a known race condition where a new search index could be created
        // after this check passes, in which case the index will be dropped when resharding commits.
        // TODO: SERVER-125557 (resolve the index-creation race)
        bool searchIndexExists = false;
        try {
            searchIndexExists = _reshardingCoordinatorExternalState->searchIndexExistsForCollection(
                opCtx.get(), _coordinatorDoc.getSourceNss());
        } catch (const DBException& ex) {
            // Since the check is best effort, any error while listing the search indexes is ignored
            // rather than failing the resharding operation.
            LOGV2(13315000,
                  "Ignoring error while checking whether the collection has search indexes",
                  logAttrs(_coordinatorDoc.getSourceNss()),
                  "error"_attr = redact(ex));
        }

        if (searchIndexExists) {
            _metrics->onSearchIndexAbort();
            uasserted(ErrorCodes::IllegalOperation,
                      str::stream()
                          << "Cannot reshard collection "
                          << _coordinatorDoc.getSourceNss().toStringForErrorMsg()
                          << " because it has MongoDB Search indexes which would be dropped. If "
                             "you still want to reshard the collection, drop the search indexes "
                             "first.");
        }

        auto isUnsplittable = _reshardingCoordinatorExternalState->getIsUnsplittable(
                                  opCtx.get(), _coordinatorDoc.getSourceNss()) ||
            (provenance && provenance.get() == ReshardingProvenanceEnum::kUnshardCollection);

        resharding::PhaseTransitionFn phaseTransitionFn = [=, this](OperationContext* opCtx,
                                                                    TxnNumber txnNumber) {
            auto updatedDocument = _coordinatorDao.transitionToPreparingToDonatePhase(
                opCtx, shardsAndChunks, txnNumber);
            return updatedDocument;
        };

        resharding::writeParticipantShardsAndTempCollInfo(
            opCtx.get(),
            _metrics.get(),
            _coordinatorDoc,
            _withPreTransitionCheck(std::move(phaseTransitionFn), &proposed),
            std::move(shardsAndChunks.initialChunks),
            std::move(zones),
            isUnsplittable);
    }

    _installCoordinatorDocFromCatalog();

    if (proposed) {
        auto opCtx = _makeOperationContext();
        _validatePostTransition(opCtx.get(), before, *proposed, postFacts);
    }

    {
        auto opCtx = _makeOperationContext();
        reshardingPauseCoordinatorAfterPreparingToDonate.pauseWhileSetAndNotCanceled(
            opCtx.get(), _ctHolder->getAbortToken());
    }
}

#endif  // RESHARDING_COORDINATOR_PART_1
#ifdef RESHARDING_COORDINATOR_PART_2

namespace {
ReshardingApproxCopySize computeApproxCopySize(OperationContext* opCtx,
                                               ReshardingCoordinatorDocument& coordinatorDoc) {
    const auto cm =
        uassertStatusOK(RoutingInformationCache::get(opCtx)->getCollectionPlacementInfoWithRefresh(
            opCtx, coordinatorDoc.getTempReshardingNss()));
    const auto numRecipientsToCopy = cm.getNShardsOwningChunks();
    iassert(ErrorCodes::BadValue,
            "Expected to find at least one recipient for the collection",
            numRecipientsToCopy > 0);

    // Compute the aggregate for the number of documents and bytes to copy.
    long aggBytesToCopy = 0, aggDocumentsToCopy = 0;
    for (auto donor : coordinatorDoc.getDonorShards()) {
        if (const auto bytesToClone = donor.getMutableState().getBytesToClone()) {
            aggBytesToCopy += *bytesToClone;
        }

        if (const auto documentsToClone = donor.getMutableState().getDocumentsToClone()) {
            aggDocumentsToCopy += *documentsToClone;
        }
    }

    // Calculate the approximate number of documents and bytes that each recipient will clone.
    ReshardingApproxCopySize approxCopySize;
    approxCopySize.setApproxBytesToCopy(aggBytesToCopy / numRecipientsToCopy);
    approxCopySize.setApproxDocumentsToCopy(aggDocumentsToCopy / numRecipientsToCopy);
    return approxCopySize;
}
}  // namespace

ExecutorFuture<void> ReshardingCoordinator::_awaitAllDonorsReadyToDonate(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    auto opCtx = _makeOperationContext();
    if (_coordinatorDao.getPhase(opCtx.get()) > CoordinatorStateEnum::kPreparingToDonate) {
        return ExecutorFuture<void>(**executor, Status::OK());
    }

    return future_util::withCancellation(
               _reshardingCoordinatorObserver->awaitAllDonorsReadyToDonate(),
               _ctHolder->getAbortToken())
        .thenRunOn(**executor)
        .then([this](ReshardingCoordinatorDocument coordinatorDocChangedOnDisk) {
            {
                auto opCtx = _makeOperationContext();
                reshardingPauseCoordinatorBeforeCloning.pauseWhileSetAndNotCanceled(
                    opCtx.get(), _ctHolder->getAbortToken());
            }

            auto highestMinFetchTimestamp = resharding::getHighestMinFetchTimestamp(
                coordinatorDocChangedOnDisk.getDonorShards());
            auto approxCopySize = [&] {
                auto opCtx = _makeOperationContext();
                return computeApproxCopySize(opCtx.get(), coordinatorDocChangedOnDisk);
            }();

            _updateCoordinatorDocStateAndCatalogEntries(
                [=, this](OperationContext* opCtx, TxnNumber txnNumber) {
                    auto now = resharding::getCurrentTime();
                    auto updatedDocument = _coordinatorDao.transitionToCloningPhase(
                        opCtx, now, highestMinFetchTimestamp, approxCopySize, txnNumber);
                    _metrics->setStartFor(ReshardingMetrics::TimedPhase::kCloning, now);
                    return updatedDocument;
                });
        })
        .then([this] {
            return resharding::waitForMajority(_ctHolder->getAbortToken(),
                                               *_cancelableOpCtxFactory);
        });
}

ExecutorFuture<void> ReshardingCoordinator::_drainBackgroundFutures(Status outerStatus) {
    auto cleanupExec = _coordinatorService->getInstanceCleanupExecutor();

    std::vector<ExecutorFuture<void>> drainFutures;
    if (_fetchNumDocumentsToCopyFuture)
        drainFutures.push_back(
            _fetchNumDocumentsToCopyFuture->thenRunOn(cleanupExec).onCompletion([](auto) {}));
    if (_donorDeltaFuture)
        drainFutures.push_back(_donorDeltaFuture->thenRunOn(cleanupExec).onCompletion([](auto) {}));
    if (_recipientDeltaFuture)
        drainFutures.push_back(
            _recipientDeltaFuture->thenRunOn(cleanupExec).onCompletion([](auto) {}));

    if (drainFutures.empty())
        return ExecutorFuture<void>(cleanupExec, outerStatus);

    return whenAll(std::move(drainFutures))
        .thenRunOn(cleanupExec)
        .onCompletion([outerStatus](auto&&) { return outerStatus; });
}

void ReshardingCoordinator::_launchDonorValidations(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    std::shared_ptr<otel::TelemetryContext> telemetryCtx) {
    _tellAllDonorsToStartChangeStreamsMonitor(executor);

    if (_fetchNumDocumentsToCopyFuture || !_metadata.getPerformVerification()) {
        return;
    }

    // Launch the documentsToCopy fetch from donors concurrently with recipient cloning.
    auto span = _startSpan(telemetryCtx,
                           otel::traces::span_names::
                               kReshardingCoordinatorFetchAndPersistNumDocumentsToCloneFromDonors);
    _fetchNumDocumentsToCopyFuture = _fetchNumDocumentsToCloneFromDonors(executor).share();
}

ExecutorFuture<std::map<ShardId, int64_t>>
ReshardingCoordinator::_fetchNumDocumentsToCloneFromDonors(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    // If documentsToCopy was already persisted (e.g. after a step-down), return the existing
    // values. We only check the first entry because it is either set on all donor shards or on none
    // of them.
    const auto& donorShards = _coordinatorDoc.getDonorShards();
    if (donorShards.front().getDocumentsToCopy().has_value()) {
        std::map<ShardId, int64_t> existing;
        for (const auto& shard : donorShards)
            existing[shard.getId()] = *shard.getDocumentsToCopy();
        return ExecutorFuture<std::map<ShardId, int64_t>>(**executor, std::move(existing));
    }

    auto fetchToken = _ctHolder->createDocumentFetchToken();

    // Create a factory tied to fetchToken (child of the abort token) so that
    // cancelDocumentFetch() kills the opCtx immediately, stopping any in-progress operations.
    auto fetchOpCtxFactory = std::make_shared<HierarchicalCancelableOperationContextFactory>(
        fetchToken, _markKilledExecutor);

    _metrics->setStartFor(ReshardingMetrics::TimedPhase::kDonorCloneCountFetchDuration,
                          resharding::getCurrentTime());

    LOGV2(9858100,
          "Start fetching the number of documents to copy from all donor shards",
          "reshardingUUID"_attr = _metadata.getReshardingUUID());

    invariant(_coordinatorDoc.getCloneTimestamp());

    return resharding::WithAutomaticRetry(
               [this, executor, fetchToken, fetchOpCtxFactory, coordinatorDoc = _coordinatorDoc] {
                   return ExecutorFuture<void>(**executor)
                       .then([this,
                              anchor = shared_from_this(),
                              executor,
                              fetchToken,
                              fetchOpCtxFactory,
                              coordinatorDoc] {
                           auto opCtx = resharding::makeReshardingOperationContext(
                               *fetchOpCtxFactory, false, _forwardableOpMetadata);

                           // If running in "relaxed" mode, instruct the receiving shards to ignore
                           // collection uuid mismatches between the local and sharding catalogs.
                           boost::optional<RouterRelaxCollectionUUIDConsistencyCheckBlock>
                               routerRelaxCollectionUUIDConsistencyCheckBlock(
                                   boost::in_place_init_if,
                                   coordinatorDoc.getRelaxed(),
                                   opCtx.get());

                           // Use a CollectionRouter because we'll target shards according to a
                           // cached routing table and send shard-versioned commands to them.
                           const auto routingInformationCache =
                               RoutingInformationCache::get(opCtx.get());
                           sharding::router::CollectionRouter router(
                               opCtx.get(), routingInformationCache, _metadata.getSourceNss());
                           return router.route(
                               "Resharding: Fetching the number of documents to copy from each "
                               "shard",
                               [&](OperationContext* opCtx, const CollectionRoutingInfo& _) {
                                   std::map<ShardId, ShardVersion> donorShardVersions;
                                   {
                                       uassertStatusOK(routingInformationCache
                                                           ->getCollectionPlacementInfoWithRefresh(
                                                               opCtx, _metadata.getSourceNss()));
                                       auto cri = uassertStatusOK(
                                           routingInformationCache->getCollectionRoutingInfoAt(
                                               opCtx,
                                               _metadata.getSourceNss(),
                                               *coordinatorDoc.getCloneTimestamp()));
                                       for (const auto& donorShard :
                                            coordinatorDoc.getDonorShards()) {
                                           donorShardVersions.emplace(
                                               donorShard.getId(),
                                               cri.getShardVersion(donorShard.getId()));
                                       }
                                   }

                                   return _reshardingCoordinatorExternalState
                                       ->getDocumentsToCopyFromDonors(
                                           opCtx,
                                           **executor,
                                           fetchToken,
                                           _metadata.getReshardingUUID(),
                                           _metadata.getSourceNss(),
                                           *coordinatorDoc.getCloneTimestamp(),
                                           donorShardVersions);
                               });
                       });
               })
        .onTransientError([this](const Status& status) {
            _metrics->onPreApplyVerificationRetry();
            LOGV2(1003571,
                  "Resharding coordinator encountered transient error while fetching the number of "
                  "documents to copy from donor shards",
                  "error"_attr = status);
        })
        .onUnrecoverableError([](const Status& status) {
            LOGV2(10494619,
                  "Resharding coordinator encountered unrecoverable error while fetching the "
                  "number of documents to copy from donor shards",
                  "error"_attr = status);
        })
        .runOn(**executor, fetchToken)
        .onCompletion([this](StatusWith<std::map<ShardId, int64_t>> swDocsToCopy) {
            _metrics->setEndFor(ReshardingMetrics::TimedPhase::kDonorCloneCountFetchDuration,
                                resharding::getCurrentTime());
            return swDocsToCopy;
        });
}

ExecutorFuture<void> ReshardingCoordinator::_verifyClonedCollection(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    if (!_metadata.getPerformVerification()) {
        return ExecutorFuture<void>(**executor);
    }

    tassert(
        12042400,
        "Expected documentsToCopy fetch future to be present before verifying cloned collection",
        _fetchNumDocumentsToCopyFuture);

    auto verifyPreApplyStart = resharding::getCurrentTime();
    _metrics->setStartFor(ReshardingMetrics::TimedPhase::kVerificationPreApplying,
                          verifyPreApplyStart);

    const Seconds timeout{resharding::gReshardingFetchDocumentsToCopyTimeoutSecs.load()};
    // timeoutFuture must match the value type of _fetchNumDocumentsToCopyFuture for whenAny.
    auto timeoutFuture = sleepFor(**executor, timeout).then([]() -> std::map<ShardId, int64_t> {
        uasserted(ErrorCodes::ExceededTimeLimit,
                  "Timed out waiting for documentsToCopy fetch from donor shards");
    });

    return future_util::withCancellation(
               whenAny(_fetchNumDocumentsToCopyFuture->thenRunOn(**executor),
                       std::move(timeoutFuture)),
               _ctHolder->getAbortToken())
        .thenRunOn(**executor)
        .then([](auto result) { return result.result; })
        .onCompletion([this](StatusWith<std::map<ShardId, int64_t>> swDocsToCopy) -> bool {
            if (_ctHolder->isAbortedOrSteppingDown()) {
                return false;
            }

            if (!swDocsToCopy.isOK()) {
                _ctHolder->cancelDocumentFetch();
                const auto& status = swDocsToCopy.getStatus();

                LOGV2(12042401,
                      "Skipping cloning verification: documentsToCopy fetch from donor "
                      "shards timed out or failed",
                      "reshardingUUID"_attr = _metadata.getReshardingUUID(),
                      "error"_attr = status);

                if (status == ErrorCodes::ExceededTimeLimit) {
                    _metrics->onPreApplyVerificationTimedOut();
                } else {
                    _metrics->onPreApplyVerificationSkipped();
                }
                return false;
            }

            const auto& documentsToCopy = swDocsToCopy.getValue();
            const auto& donorShards = _coordinatorDoc.getDonorShards();
            if (documentsToCopy.size() != donorShards.size() ||
                std::any_of(donorShards.begin(), donorShards.end(), [&](const auto& s) {
                    return !documentsToCopy.count(s.getId());
                })) {
                LOGV2(10324200,
                      "Skipping cloning verification: documentsToCopy map does not match donor "
                      "shards",
                      "reshardingUUID"_attr = _metadata.getReshardingUUID(),
                      "expectedSize"_attr = donorShards.size(),
                      "actualSize"_attr = documentsToCopy.size());
                _metrics->onPreApplyVerificationSkipped();
                return false;
            }

            auto opCtx = _makeOperationContext();
            auto updatedCoordinatorDoc =
                _coordinatorDao.updateNumberOfDocsToCopy(opCtx.get(), documentsToCopy);
            if (_shouldValidateTransitions()) {
                tassertNoThrow(validateCoordinatorDocumentsToCopyWrite(
                    _coordinatorDoc, updatedCoordinatorDoc, documentsToCopy));
            }
            _installCoordinatorDoc(updatedCoordinatorDoc);

            LOGV2(9858106,
                  "Finished fetching the number of documents to copy from all donor shards",
                  "reshardingUUID"_attr = _metadata.getReshardingUUID());
            return true;
        })
        .then([this, executor](bool shouldVerify) -> ExecutorFuture<void> {
            if (!shouldVerify) {
                return ExecutorFuture<void>(**executor);
            }

            return resharding::waitForMajority(_ctHolder->getAbortToken(), *_cancelableOpCtxFactory)
                .thenRunOn(**executor)
                .then([this, executor] {
                    auto opCtx = _makeOperationContext();
                    try {
                        _reshardingCoordinatorExternalState->verifyClonedCollection(
                            opCtx.get(), **executor, _ctHolder->getAbortToken(), _coordinatorDoc);
                        _metrics->onPreApplyVerificationSuccess();
                    } catch (...) {
                        _metrics->onPreApplyVerificationFailure();
                        throw;
                    }
                });
        })
        .onCompletion([this](Status status) -> Status {
            _metrics->setEndFor(ReshardingMetrics::TimedPhase::kVerificationPreApplying,
                                resharding::getCurrentTime());
            auto opCtx = _makeOperationContext();
            auto durationMillis = _metrics->getElapsed<Milliseconds>(
                ReshardingMetrics::TimedPhase::kVerificationPreApplying,
                opCtx->getServiceContext()->getFastClockSource());
            LOGV2(9858412,
                  "Verification before applying completed",
                  "reshardingUUID"_attr = _metadata.getReshardingUUID(),
                  "duration"_attr = durationMillis);
            return status;
        });
}

ExecutorFuture<void> ReshardingCoordinator::_awaitAllRecipientsFinishedCloning(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    auto opCtx = _makeOperationContext();
    if (_coordinatorDao.getPhase(opCtx.get()) > CoordinatorStateEnum::kCloning) {
        return ExecutorFuture<void>(**executor, Status::OK());
    }

    return future_util::withCancellation(
               _reshardingCoordinatorObserver->awaitAllRecipientsFinishedCloning(),
               _ctHolder->getAbortToken())
        .thenRunOn(**executor)
        .then([this, executor](ReshardingCoordinatorDocument) {
            return _verifyClonedCollection(executor);
        })
        .then([this] {
            {
                auto opCtx = _makeOperationContext();
                reshardingPauseCoordinatorBeforeApplying.pauseWhileSetAndNotCanceled(
                    opCtx.get(), _ctHolder->getAbortToken());
            }

            this->_updateCoordinatorDocStateAndCatalogEntries(
                [=, this](OperationContext* opCtx, TxnNumber txnNumber) {
                    auto now = resharding::getCurrentTime();
                    auto updatedDocument =
                        _coordinatorDao.transitionToApplyingPhase(opCtx, now, txnNumber);

                    _metrics->setEndFor(ReshardingMetrics::TimedPhase::kCloning, now);
                    _metrics->setStartFor(ReshardingMetrics::TimedPhase::kApplying, now);
                    return updatedDocument;
                });
        })
        .then([this] {
            return resharding::waitForMajority(_ctHolder->getAbortToken(),
                                               *_cancelableOpCtxFactory);
        });
}

void ReshardingCoordinator::_startCommitMonitor(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    if (_commitMonitor) {
        return;
    }

    _commitMonitor = std::make_shared<resharding::CoordinatorCommitMonitor>(
        _metrics,
        _coordinatorDoc.getSourceNss(),
        resharding::extractShardIdsFromParticipantEntries(_coordinatorDoc.getDonorShards()),
        resharding::extractShardIdsFromParticipantEntries(_coordinatorDoc.getRecipientShards()),
        **executor,
        _ctHolder->getCommitMonitorToken(),
        _coordinatorDoc.getDemoMode()
            ? 0
            : resharding::gReshardingDelayBeforeRemainingOperationTimeQueryMillis.load());

    _commitMonitorQuiesced = _commitMonitor->waitUntilRecipientsAreWithinCommitThreshold()
                                 .thenRunOn(**executor)
                                 .onCompletion([this](Status status) {
                                     _fulfillOkayToEnterCritical(status);
                                     return status;
                                 })
                                 .share();
}

#endif  // RESHARDING_COORDINATOR_PART_2
#ifdef RESHARDING_COORDINATOR_PART_3

ExecutorFuture<void> ReshardingCoordinator::_awaitAllRecipientsFinishedApplying(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    if (_coordinatorDoc.getState() > CoordinatorStateEnum::kApplying) {
        return ExecutorFuture<void>(**executor, Status::OK());
    }

    return ExecutorFuture<void>(**executor)
        .then([this, executor] {
            _startCommitMonitor(executor);

            LOGV2(5391602, "Resharding operation waiting for an okay to enter critical section");

            // The _reshardingCoordinatorObserver->awaitAllRecipientsInStrictConsistency() future is
            // used for reporting recipient shard errors encountered during the Applying phase and
            // in turn aborting the resharding operation.
            // For all other cases, the _canEnterCritical.getFuture() resolves first and the
            // operation can then proceed to entering the critical section depending on the status
            // returned.
            return future_util::withCancellation(
                       whenAny(
                           _canEnterCritical.getFuture().thenRunOn(**executor),
                           _reshardingCoordinatorObserver->awaitAllRecipientsInStrictConsistency()
                               .thenRunOn(**executor)
                               .ignoreValue()),
                       _ctHolder->getAbortToken())
                .thenRunOn(**executor)
                .then([](auto result) { return result.result; })
                .onCompletion([this](Status status) {
                    _ctHolder->cancelCommitMonitor();
                    if (status.isOK()) {
                        LOGV2(5391603,
                              "Resharding operation is okay to enter critical section",
                              "coordinatorAllShardsHighestRemainingOperationTimeEstimated"_attr =
                                  _metrics->getHighEstimateRemainingTimeMillis());
                    }
                    return status;
                });
        })
        .then([this, executor] {
            {
                auto opCtx = _makeOperationContext();
                reshardingPauseCoordinatorBeforeBlockingWrites.pauseWhileSetAndNotCanceled(
                    opCtx.get(), _ctHolder->getAbortToken());
            }

            // set the criticalSectionExpiresAt on the coordinator doc
            const auto now = (*executor)->now();
            const auto criticalSectionTimeout =
                Milliseconds(resharding::gReshardingCriticalSectionTimeoutMillis.load());
            const auto criticalSectionExpiresAt = now + criticalSectionTimeout;

            _updateCoordinatorDocStateAndCatalogEntries(
                [=, this](OperationContext* opCtx, TxnNumber txnNumber) {
                    auto updatedDocument = _coordinatorDao.transitionToBlockingWritesPhase(
                        opCtx, now, criticalSectionExpiresAt, txnNumber);
                    _metrics->setStartFor(ReshardingMetrics::TimedPhase::kCriticalSection, now);
                    return updatedDocument;
                });
        })
        .then([this] {
            return resharding::waitForMajority(_ctHolder->getAbortToken(),
                                               *_cancelableOpCtxFactory);
        })
        .thenRunOn(**executor)
        .then([this, executor] {
            const auto criticalSectionTimeout =
                Milliseconds(resharding::gReshardingCriticalSectionTimeoutMillis.load());
            const auto criticalSectionExpiresAt = (*executor)->now() + criticalSectionTimeout;

            LOGV2_INFO(
                5573001, "Engaging critical section", "timeoutAt"_attr = criticalSectionExpiresAt);

            _setCriticalSectionTimeoutCallback(executor, criticalSectionExpiresAt);

            pauseAfterEngagingCriticalSection.pauseWhileSet();
        });
}

void ReshardingCoordinator::_persistRecipientDocumentsDelta(
    OperationContext* opCtx, const std::map<ShardId, int64_t>& recipientDelta) {
    if (recipientDelta.empty()) {
        return;
    }

    const auto& recipientShards = _coordinatorDoc.getRecipientShards();
    std::map<ShardId, int64_t> recipientDocumentsFinal;

    tassert(12723403,
            str::stream() << "Number of shards from recipientDelta does not "
                             "match expected number of recipient shards.",
            recipientDelta.size() == recipientShards.size());

    for (const auto& recipientShard : recipientShards) {
        auto it = recipientDelta.find(recipientShard.getId());
        tassert(12723404,
                str::stream() << "Recipient shard " << recipientShard.getId()
                              << " not found in recipientDelta map",
                it != recipientDelta.end());
        auto numDocumentsCloned = recipientShard.getMutableState().getNumDocumentsCloned();
        tassert(12723405,
                str::stream() << "Expected the number of documents cloned on recipient shard '"
                              << recipientShard.getId() << "' to have been set",
                numDocumentsCloned);
        recipientDocumentsFinal.emplace(recipientShard.getId(), *numDocumentsCloned + it->second);
    }

    auto updatedCoordinatorDoc =
        _coordinatorDao.updateRecipientDocumentsFinal(opCtx, recipientDocumentsFinal);
    if (_shouldValidateTransitions()) {
        tassertNoThrow(validateCoordinatorRecipientDocumentsFinalWrite(
            _coordinatorDoc, updatedCoordinatorDoc, recipientDelta));
    }
    _installCoordinatorDoc(updatedCoordinatorDoc);

    LOGV2(12723406,
          "Finished fetching the change in the number of documents from all recipient shards",
          "reshardingUUID"_attr = _coordinatorDoc.getReshardingUUID());
}

void ReshardingCoordinator::_persistDonorDocumentsDelta(OperationContext* opCtx,
                                                        std::map<ShardId, int64_t> documentsDelta) {
    // This means that we didn't try to fetch the documents because verification was not enabled or
    // we've already persisted the final numbers.
    if (documentsDelta.empty()) {
        return;
    }

    const auto& donorShards = _coordinatorDoc.getDonorShards();
    std::map<ShardId, int64_t> documentsFinal;
    tassert(10324202,
            str::stream() << "Number of shards from documentsFinal does not "
                             "match expected number of donor shards.",
            documentsDelta.size() == donorShards.size());

    for (auto& donorShard : donorShards) {
        auto it = documentsDelta.find(donorShard.getId());
        tassert(10324203,
                str::stream() << "Donor shard " << donorShard.getId()
                              << " not found in documentsDelta map",
                it != documentsDelta.end());
        auto documentsToCopy = donorShard.getDocumentsToCopy();
        tassert(1003582,
                str::stream() << "Expected the number of documents to copy from the "
                                 "donor shard '"
                              << donorShard.getId() << "' to have been set",
                documentsToCopy);
        documentsFinal.emplace(donorShard.getId(), *documentsToCopy + it->second);
    }

    auto updatedCoordinatorDoc =
        _coordinatorDao.updateNumberOfDocsCopiedFinal(opCtx, documentsFinal);
    if (_shouldValidateTransitions()) {
        tassertNoThrow(validateCoordinatorDonorDocumentsFinalWrite(
            _coordinatorDoc, updatedCoordinatorDoc, documentsDelta));
    }
    _installCoordinatorDoc(updatedCoordinatorDoc);

    LOGV2(1003583,
          "Finished fetching the change in the number of documents from all donor shards",
          "reshardingUUID"_attr = _coordinatorDoc.getReshardingUUID());
}

ExecutorFuture<ReshardingCoordinatorDocument>
ReshardingCoordinator::_awaitAllRecipientsInStrictConsistency(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    if (_coordinatorDoc.getState() > CoordinatorStateEnum::kBlockingWrites) {
        // If in recovery, just return the existing _stateDoc.
        return ExecutorFuture<ReshardingCoordinatorDocument>(**executor, _coordinatorDoc);
    }

    // ensure that the critical section timeout handler is still set
    if (!_criticalSectionTimeoutCbHandle &&
        _coordinatorDoc.getCriticalSectionExpiresAt().has_value()) {
        _setCriticalSectionTimeoutCallback(executor,
                                           _coordinatorDoc.getCriticalSectionExpiresAt().value());
    }
    return future_util::withCancellation(
               _reshardingCoordinatorObserver->awaitAllRecipientsInStrictConsistency(),
               _ctHolder->getAbortToken())
        .thenRunOn(**executor);
}

ReshardingCoordinatorDocument ReshardingCoordinator::_verifyFinalCollection(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    ReshardingCoordinatorDocument coordinatorDocChangedOnDisk) {
    if (!_metadata.getPerformVerification()) {
        return coordinatorDocChangedOnDisk;
    }

    if (_coordinatorDoc.getState() > CoordinatorStateEnum::kBlockingWrites) {
        // If in recovery, there is no need to re-verify the final collection, just return the
        // existing _stateDoc.
        return coordinatorDocChangedOnDisk;
    }

    // If documentsToCopy was never fetched (e.g. the fetch timed out during cloning),
    // we cannot compute documentsFinal, so skip final verification.
    // Check the first donor shard only because documentsToCopy is either set for all or none.
    if (!_coordinatorDoc.getDonorShards().front().getDocumentsToCopy()) {
        LOGV2(12042402,
              "Skipping final collection verification because cloning verification was incomplete",
              "reshardingUUID"_attr = _metadata.getReshardingUUID());
        _metrics->onPreCommitVerificationSkipped();
        return coordinatorDocChangedOnDisk;
    }

    // All recipients have just reached strict consistency, so 'reachedStrictConsistencyTime' is
    // when the donor/recipient delta wait can begin. The deadline is a share of the
    // critical-section time still remaining.
    auto reachedStrictConsistencyTime = (*executor)->now();
    auto opCtx = _makeOperationContext();

    opCtx->setDeadlineByDate(
        resharding::computeVerificationDeadline(_coordinatorDoc, reachedStrictConsistencyTime),
        ErrorCodes::ExceededTimeLimit);

    auto verifyPreCommitStart = resharding::getCurrentTime();
    _metrics->setStartFor(ReshardingMetrics::TimedPhase::kVerificationPreCommit,
                          verifyPreCommitStart);

    // Phase 1: Fetch deltas. If this fails for any reason (including deadline expiry), skip
    // validation entirely.
    bool deltasFetched = false;
    try {
        _persistDonorDocumentsDelta(opCtx.get(), _donorDeltaFuture->get(opCtx.get()));
        _persistRecipientDocumentsDelta(opCtx.get(), _recipientDeltaFuture->get(opCtx.get()));

        // Fetch the coordinator doc from disk since the 'coordinatorDocChangedOnDisk'
        // above came from the OpObserver and may not reflect the latest version
        // coordinator doc because the write to populate donor 'documentsFinal' metrics
        // (to be used for verification) may occur after all recipients have reached
        // strict consistency and updated the coordinator doc.
        coordinatorDocChangedOnDisk = resharding::getCoordinatorDoc(
            opCtx.get(), coordinatorDocChangedOnDisk.getReshardingUUID());
        deltasFetched = true;
    } catch (const DBException& ex) {
        if (ex.code() == ErrorCodes::ExceededTimeLimit) {
            LOGV2_WARNING(
                12178802,
                "Skipping resharding verification because a participant's change-streams monitor "
                "did not complete before the deadline",
                "reshardingUUID"_attr = _metadata.getReshardingUUID(),
                "error"_attr = redact(ex.toString()));
            _metrics->onPreCommitVerificationTimedOut();
        } else {
            LOGV2_WARNING(
                12178803,
                "Unexpected error when fetching deltas from participant change-streams monitors, "
                "skipping resharding verification",
                "reshardingUUID"_attr = _metadata.getReshardingUUID(),
                "error"_attr = redact(ex.toString()));
            _metrics->onPreCommitVerificationSkipped();
        }
    }

    // Phase 2: Validate the deltas we successfully fetched.
    if (deltasFetched) {
        try {
            _reshardingCoordinatorExternalState->verifyFinalCollection(opCtx.get(),
                                                                       coordinatorDocChangedOnDisk);
            _metrics->onPreCommitVerificationSuccess();
        } catch (const ExceptionFor<ErrorCodes::ReshardingValidationIncompleteData>& ex) {
            LOGV2_WARNING(1091841,
                          "Failed to verify the temporary resharding collection after reaching "
                          "strict consistency",
                          "error"_attr = redact(ex.toString()));
            _metrics->onPreCommitVerificationSkipped();
        } catch (...) {
            _metrics->onPreCommitVerificationFailure();
            throw;
        }
    }

    auto verifyPreCommitEnd = resharding::getCurrentTime();
    _metrics->setEndFor(ReshardingMetrics::TimedPhase::kVerificationPreCommit, verifyPreCommitEnd);
    LOGV2(9858413,
          "Verification before commit completed",
          "reshardingUUID"_attr = _metadata.getReshardingUUID(),
          "durationMillis"_attr =
              durationCount<Milliseconds>(verifyPreCommitEnd - verifyPreCommitStart));

    return coordinatorDocChangedOnDisk;
}

void ReshardingCoordinator::_setCriticalSectionTimeoutCallback(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    Date_t criticalSectionExpiresAt) {
    auto swCbHandle = (*executor)->scheduleWorkAt(
        criticalSectionExpiresAt, [this](const executor::TaskExecutor::CallbackArgs& cbData) {
            if (!cbData.status.isOK()) {
                return;
            }
            _reshardingCoordinatorObserver->onCriticalSectionTimeout();
            _ctHolder->abort(resharding::kCriticalTimeoutAbortReason);
        });

    auto scheduleTimeoutStatus = swCbHandle.getStatus();
    if (!scheduleTimeoutStatus.isOK()) {
        _reshardingCoordinatorObserver->interrupt(scheduleTimeoutStatus);
        uassertStatusOK(scheduleTimeoutStatus);
    }

    _criticalSectionTimeoutCbHandle = swCbHandle.getValue();
}


void ReshardingCoordinator::_commit(const ReshardingCoordinatorDocument& coordinatorDoc) {
    if (_coordinatorDoc.getState() > CoordinatorStateEnum::kBlockingWrites) {
        invariant(_coordinatorDoc.getState() != CoordinatorStateEnum::kAborting);
        return;
    }

    {
        // An earlier attempt may have committed the decision without the in-memory state
        // observing it, e.g. if it failed with a retriable error before reloading the doc. The
        // operation has then passed the point of no return so reconcile with the durable state.
        auto opCtx = _makeOperationContext();
        auto durableDoc =
            resharding::tryGetCoordinatorDoc(opCtx.get(), _coordinatorDoc.getReshardingUUID());
        if (durableDoc && durableDoc->getState() >= CoordinatorStateEnum::kCommitting) {
            installCoordinatorDocOnStateTransition(opCtx.get(), *durableDoc);
            return;
        }
    }

    const auto before = _coordinatorDoc;
    ReshardingCoordinatorDocument updatedCoordinatorDoc = coordinatorDoc;
    updatedCoordinatorDoc.setState(CoordinatorStateEnum::kCommitting);
    boost::optional<ReshardingCoordinatorDocument> proposed;

    {
        auto opCtx = _makeOperationContext();
        reshardingPauseCoordinatorBeforeDecisionPersisted.pauseWhileSetAndNotCanceled(
            opCtx.get(), _ctHolder->getAbortToken());

        // The new epoch and timestamp to use for the resharded collection to indicate that the
        // collection is a new incarnation of the namespace
        auto newCollectionEpoch = OID::gen();
        auto newCollectionTimestamp = [&] {
            const auto now = VectorClock::get(opCtx.get())->getTime();
            return now.clusterTime().asTimestamp();
        }();

        // Retrieve the exact placement of the resharded collection from the routing table.
        // The 'recipientShards' field of the coordinator doc cannot be used for this purpose as it
        // always includes the primary shard for the parent database (even when it doesn't own any
        // chunk under the new key pattern).
        auto reshardedCollectionPlacement = [&] {
            std::set<ShardId> collectionPlacement;
            std::vector<ShardId> collectionPlacementAsVector;

            const auto cm =
                uassertStatusOK(RoutingInformationCache::get(opCtx.get())
                                    ->getCollectionPlacementInfoWithRefresh(
                                        opCtx.get(), coordinatorDoc.getTempReshardingNss()));

            cm.getAllShardIds(&collectionPlacement);

            collectionPlacementAsVector.reserve(collectionPlacement.size());
            for (auto& elem : collectionPlacement) {
                collectionPlacementAsVector.emplace_back(elem);
            }
            return collectionPlacementAsVector;
        }();

        resharding::DecisionPreWriteCheck preWriteCheck;
        if (_shouldValidateTransitions()) {
            preWriteCheck =
                [this, facts = _gatherTransitionFacts(), &updatedCoordinatorDoc, &proposed](
                    OperationContext*, TxnNumber, const ReshardingCoordinatorDocument& before) {
                    // The decision write leaves participant entries as read here.
                    proposed = updatedCoordinatorDoc;
                    proposed->setDonorShards(before.getDonorShards());
                    proposed->setRecipientShards(before.getRecipientShards());
                    _validatePreTransition(before, *proposed, facts);
                };
        }

        resharding::writeDecisionPersistedState(opCtx.get(),
                                                _metrics.get(),
                                                updatedCoordinatorDoc,
                                                std::move(newCollectionEpoch),
                                                std::move(newCollectionTimestamp),
                                                reshardedCollectionPlacement,
                                                std::move(preWriteCheck));
    }

    // Update the in memory state
    _installCoordinatorDocFromCatalog();

    if (proposed) {
        auto opCtx = _makeOperationContext();
        _validatePostTransition(opCtx.get(), before, *proposed);
    }
}

void ReshardingCoordinator::_generateCommitNotificationForChangeStreams(
    OperationContext* opCtx,
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    ChangeStreamCommitNotificationMode mode) {

    if (mode == ChangeStreamCommitNotificationMode::BeforeWriteOnCatalog &&
        _coordinatorDoc.getState() >= CoordinatorStateEnum::kCommitting) {
        return;
    }

    CollectionResharded eventNotification(_coordinatorDoc.getSourceNss(),
                                          _coordinatorDoc.getSourceUUID(),
                                          _coordinatorDoc.getReshardingUUID(),
                                          _coordinatorDoc.getReshardingKey().toBSON());
    eventNotification.setSourceKey(_coordinatorDoc.getSourceKey());
    eventNotification.setNumInitialChunks(_coordinatorDoc.getNumInitialChunks());
    eventNotification.setUnique(_coordinatorDoc.getUnique());
    eventNotification.setCollation(_coordinatorDoc.getCollation());
    // Set the identity of the collection that is currently associated to the set of zones
    // created during resharding, based on whether this notification is being generated
    // before of after committing on the global catalog.
    eventNotification.setReferenceToZoneList(
        mode == ChangeStreamCommitNotificationMode::BeforeWriteOnCatalog
            ? _coordinatorDoc.getTempReshardingNss()
            : _coordinatorDoc.getSourceNss());
    if (const auto& provenance = _metadata.getProvenance()) {
        eventNotification.setProvenance(provenance);
    }
    ShardsvrNotifyShardingEventRequest request(notify_sharding_event::kCollectionResharded,
                                               eventNotification.toBSON());

    const auto& notifierShard = _getChangeStreamNotifierShardId();

    // In case the recipient is running a legacy binary, swallow the error.
    try {
        resharding::sendReshardingCommand(opCtx,
                                          _getNewSession(opCtx),
                                          std::move(request),
                                          _ctHolder->getStepdownToken(),
                                          executor,
                                          {notifierShard});
    } catch (const ExceptionFor<ErrorCodes::UnsupportedShardingEventNotification>& e) {
        LOGV2_WARNING(7403100,
                      "Unable to generate op entry on reshardCollection commit",
                      "error"_attr = redact(e.toStatus()));
    }
}

void ReshardingCoordinator::_generatePlacementChangeNotificationForChangeStreams(
    OperationContext* opCtx, const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {

    const auto placementChangeTime = [&] {
        const auto reshardedColl =
            ShardingCatalogManager::get(opCtx)->localCatalogClient()->getCollection(
                opCtx, _coordinatorDoc.getSourceNss());
        return reshardedColl.getTimestamp();
    }();
    NamespacePlacementChanged eventNotification(_coordinatorDoc.getSourceNss(),
                                                placementChangeTime);
    ShardsvrNotifyShardingEventRequest request(notify_sharding_event::kNamespacePlacementChanged,
                                               eventNotification.toBSON());

    const auto& notifierShard = _getChangeStreamNotifierShardId();

    // In case the recipient is running a legacy binary, swallow the error.
    try {
        resharding::sendReshardingCommand(opCtx,
                                          _getNewSession(opCtx),
                                          std::move(request),
                                          _ctHolder->getStepdownToken(),
                                          executor,
                                          {notifierShard});
    } catch (const ExceptionFor<ErrorCodes::UnsupportedShardingEventNotification>& e) {
        tasserted(
            10674000,
            str::stream() << "Unable to generate op entry on namespacePlacementChanged commit:"
                          << redact(e.toStatus()));
    }
}

ExecutorFuture<void> ReshardingCoordinator::_awaitAllParticipantShardsDone(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    auto coordinatorDocFuture = [&]() -> ExecutorFuture<ReshardingCoordinatorDocument> {
        if (_coordinatorDoc.getAbortReason()) {
            // All participants are guaranteed to be done at this point. AbortReshardCollection
            // ensures that all initialized participants have completed, and since the command
            // carries a higher txnNumber (via OSI), no new participants can initialize after it is
            // sent. Therefore, it is safe to skip the observer wait.
            LOGV2_DEBUG(9285700,
                        1,
                        "Skipping participant observer wait: command OSI ordering guarantees "
                        "participants will self-abort.",
                        "reshardingUUID"_attr = _coordinatorDoc.getReshardingUUID());
            return ExecutorFuture<ReshardingCoordinatorDocument>(**executor, _coordinatorDoc);
        }

        std::vector<ExecutorFuture<ReshardingCoordinatorDocument>> futures;
        futures.emplace_back(
            _reshardingCoordinatorObserver->awaitAllRecipientsDone().thenRunOn(**executor));
        futures.emplace_back(
            _reshardingCoordinatorObserver->awaitAllDonorsDone().thenRunOn(**executor));
        return whenAllSucceed(std::move(futures)).thenRunOn(**executor).then([](const auto& docs) {
            return docs[1];
        });
    }();

    // We only allow the stepdown token to cancel operations after progressing past
    // kCommitting.
    return future_util::withCancellation(std::move(coordinatorDocFuture),
                                         _ctHolder->getStepdownToken())
        .thenRunOn(**executor)
        .then([this, executor](const ReshardingCoordinatorDocument& coordinatorDoc) {
            auto opCtx = _makeOperationContext();

            boost::optional<Status> abortReason;
            if (coordinatorDoc.getAbortReason()) {
                abortReason = resharding::getStatusFromAbortReason(coordinatorDoc);
            }

            if (!abortReason) {
                // (SERVER-54231) Ensure every catalog entry referring the source uuid is
                // cleared out on every shard.
                const auto allShardIds =
                    Grid::get(opCtx.get())->shardRegistry()->getAllShardIds(opCtx.get());
                const auto& nss = coordinatorDoc.getSourceNss();
                const auto& notMatchingThisUUID = coordinatorDoc.getReshardingUUID();
                auto cmd = ShardsvrDropCollectionIfUUIDNotMatchingWithWriteConcernRequest(
                    nss, notMatchingThisUUID);

                resharding::sendReshardingCommand(opCtx.get(),
                                                  _getNewSession(opCtx.get()),
                                                  cmd,
                                                  _ctHolder->getStepdownToken(),
                                                  executor,
                                                  allShardIds);

                // Additionally, ensure that no more stale chunks are present on the authoritative
                // shard catalog. At this point there are no users of the old chunks anymore, so
                // this can be done outside of a critical section.
                if (coordinatorDoc.getAuthoritativeMetadataAccessLevel() >=
                    ReshardingAuthoritativeMetadataAccessLevelEnum::kWritesAllowed) {
                    resharding::tellAllShardsToCleanupStaleChunks(opCtx.get(),
                                                                  _getNewSession(opCtx.get()),
                                                                  allShardIds,
                                                                  coordinatorDoc.getSourceNss(),
                                                                  coordinatorDoc.getSourceUUID(),
                                                                  _ctHolder->getStepdownToken(),
                                                                  executor);
                }
            }

            reshardingPauseCoordinatorBeforeRemovingStateDoc.pauseWhileSetAndNotCanceled(
                opCtx.get(), _ctHolder->getStepdownToken());

            // Notify metrics as the operation is now complete for external observers.
            markCompleted(abortReason ? *abortReason : Status::OK(), _metrics.get());
            return _cleanupCoordinator(executor, abortReason);
        });
}

bool ReshardingCoordinator::_shouldValidateTransitions() const {
    return resharding::isTransitionValidationEnabled(_forwardableOpMetadata);
}

CoordinatorTransitionFacts ReshardingCoordinator::_gatherTransitionFacts() const {
    CoordinatorTransitionFacts facts;
    // A set handle is enough: the timer is cancelled only when the run chain completes, and a
    // fired timer aborts the resharding.
    facts.criticalSectionTimeoutScheduled = static_cast<bool>(_criticalSectionTimeoutCbHandle);
    {
        std::lock_guard lg(_fulfillmentMutex);
        auto canEnterCritical = _canEnterCritical.getFuture();
        facts.canEnterCritical = canEnterCritical.isReady() && canEnterCritical.getNoThrow().isOK();
        auto coordinatorDocWritten = _coordinatorDocWrittenPromise.getFuture();
        facts.coordinatorDocWrittenFulfilled =
            coordinatorDocWritten.isReady() && coordinatorDocWritten.getNoThrow().isOK();
    }
    return facts;
}

void ReshardingCoordinator::_validatePreTransition(const ReshardingCoordinatorDocument& before,
                                                   const ReshardingCoordinatorDocument& proposed,
                                                   const CoordinatorTransitionFacts& facts) const {
    const ReshardingCoordinatorDocument* proposedToValidate = &proposed;
    boost::optional<ReshardingCoordinatorDocument> corrupted;
    reshardingCoordinatorCorruptDocBeforeValidation.executeIf(
        [&](const BSONObj&) {
            corrupted.emplace(proposed);
            corrupted->setApproxBytesToCopy(-1);
            proposedToValidate = &*corrupted;
        },
        [&](const BSONObj& data) {
            return !data["post"].trueValue() &&
                data.getStringField("state") == idl::serialize(proposed.getState());
        });

    const auto result = validateCoordinatorPreTransition(
        {.before = before, .proposed = *proposedToValidate, .facts = facts});
    // Throwing while aborting or exiting would prevent the coordinator from cleaning up, so only
    // fail the tripwire there. Earlier edges throw before the write commits and so abort.
    const auto to = proposed.getState();
    if (to == CoordinatorStateEnum::kAborting || to == CoordinatorStateEnum::kQuiesced ||
        to == CoordinatorStateEnum::kDone) {
        tassertNoThrow(result.status);
    } else {
        tassert(result.status);
    }
}

void ReshardingCoordinator::_reportPostTransitionViolation(CoordinatorStateEnum to,
                                                           const Status& status) {
    // TODO(SERVER-139949): Throw on kPreparingToDonate once its errors are no longer dropped.
    if (to == CoordinatorStateEnum::kInitializing || to == CoordinatorStateEnum::kCloning ||
        to == CoordinatorStateEnum::kApplying || to == CoordinatorStateEnum::kBlockingWrites) {
        tassert(status);
    } else {
        tassertNoThrow(status);
    }
}

void ReshardingCoordinator::_validatePostTransition(OperationContext* opCtx,
                                                    const ReshardingCoordinatorDocument& before,
                                                    const ReshardingCoordinatorDocument& proposed,
                                                    CoordinatorTransitionFacts facts) const {
    if (!_shouldValidateTransitions()) {
        return;
    }

    boost::optional<ReshardingCoordinatorDocument> durable;
    try {
        durable = resharding::tryGetCoordinatorDoc(opCtx, _coordinatorDoc.getReshardingUUID());
        resharding::readCoordinatorCatalog(
            opCtx, _coordinatorDoc.getCommonReshardingMetadata(), &facts);
    } catch (const DBException& ex) {
        LOGV2_WARNING(13840100,
                      "Skipping coordinator post-transition validation because the catalog "
                      "could not be read back",
                      "reshardingUUID"_attr = _coordinatorDoc.getReshardingUUID(),
                      "error"_attr = redact(ex.toStatus()));
        return;
    }

    reshardingCoordinatorCorruptDocBeforeValidation.executeIf(
        [&](const BSONObj&) {
            if (durable) {
                durable->setApproxBytesToCopy(-1);
            }
        },
        [&](const BSONObj& data) {
            return data["post"].trueValue() &&
                data.getStringField("state") == idl::serialize(proposed.getState());
        });

    _reportPostTransitionViolation(
        proposed.getState(),
        validateCoordinatorPostTransition(
            {.before = before, .proposed = proposed, .durable = durable, .facts = facts})
            .status);
}

void ReshardingCoordinator::_validatePreTransitionIfEnabled(
    const ReshardingCoordinatorDocument& before,
    const ReshardingCoordinatorDocument& proposed) const {
    if (_shouldValidateTransitions()) {
        _validatePreTransition(before, proposed, _gatherTransitionFacts());
    }
}

resharding::PhaseTransitionFn ReshardingCoordinator::_withPreTransitionCheck(
    resharding::PhaseTransitionFn phaseTransitionFn,
    boost::optional<ReshardingCoordinatorDocument>* proposedOut) {
    if (!_shouldValidateTransitions()) {
        return phaseTransitionFn;
    }
    return [this,
            phaseTransitionFn = std::move(phaseTransitionFn),
            proposedOut,
            facts = _gatherTransitionFacts()](OperationContext* opCtx, TxnNumber txnNumber) {
        auto before = _coordinatorDao.getDocument(opCtx, txnNumber);
        auto proposed = phaseTransitionFn(opCtx, txnNumber);
        _validatePreTransition(before, proposed, facts);
        if (proposedOut) {
            *proposedOut = proposed;
        }
        return proposed;
    };
}

void ReshardingCoordinator::_validateCommittedExit(
    OperationContext* opCtx,
    const boost::optional<ReshardingCoordinatorDocument>& before,
    const ReshardingCoordinatorDocument& after) const {
    if (!_shouldValidateTransitions() || !before || before->getState() == after.getState()) {
        return;
    }
    // The cleanup transaction reads `before` itself, so the pre check cannot run inside it. Exit
    // edges never throw, so checking after the commit loses nothing.
    _validatePreTransition(*before, after, _gatherTransitionFacts());
    _validatePostTransition(opCtx, *before, after);
}

void ReshardingCoordinator::_updateCoordinatorDocStateAndCatalogEntries(
    resharding::PhaseTransitionFn phaseTransitionFn) {
    const auto before = _coordinatorDoc;
    boost::optional<ReshardingCoordinatorDocument> proposed;
    {
        auto opCtx = _makeOperationContext();
        resharding::writeStateTransitionAndCatalogUpdatesThenBumpCollectionPlacementVersions(
            opCtx.get(),
            _metrics.get(),
            _coordinatorDoc,
            _withPreTransitionCheck(std::move(phaseTransitionFn), &proposed));
    }

    _installCoordinatorDocFromCatalog();

    if (proposed) {
        auto opCtx = _makeOperationContext();
        _validatePostTransition(opCtx.get(), before, *proposed);
    }
}

ExecutorFuture<void> ReshardingCoordinator::_cleanupCoordinator(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    boost::optional<Status> abortReason) {
    const auto& stepdownToken = _ctHolder->getStepdownToken();

    return resharding::runUntilSuccessOrStepdown(
        [this, abortReason] {
            auto opCtx = _makeOperationContext();
            _resumeMigrations(opCtx.get());
            _releaseSession(opCtx.get());
            // Used for the cleanup before the util's transaction, which rereads the document.
            auto cleanupInput =
                resharding::tryGetCoordinatorDoc(opCtx.get(), _coordinatorDoc.getReshardingUUID())
                    .value_or(_coordinatorDoc);
            auto outcome = resharding::removeOrQuiesceCoordinatorDocAndRemoveReshardingFields(
                opCtx.get(), _metrics.get(), cleanupInput, abortReason);
            _validateCommittedExit(opCtx.get(), outcome.before, outcome.after);
            installCoordinatorDocOnStateTransition(opCtx.get(), outcome.after);
        },
        **executor,
        stepdownToken,
        [this](const Status& retryStatus) {
            _metrics->onCoordinatorRetry("_cleanupCoordinator");
            LOGV2(13162902,
                  "Resharding coordinator encountered error during cleanup, retrying",
                  "error"_attr = retryStatus);
        });
}

#endif  // RESHARDING_COORDINATOR_PART_3
#ifdef RESHARDING_COORDINATOR_PART_4

void ReshardingCoordinator::_initializeAllDonors(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    invariant(_coordinatorDoc.getState() == CoordinatorStateEnum::kPreparingToDonate);
    auto opCtx = _makeOperationContext();
    resharding::tellAllDonorsToInitialize(opCtx.get(),
                                          _getNewSession(opCtx.get()),
                                          _coordinatorDoc,
                                          _ctHolder->getStepdownToken(),
                                          executor);
}

void ReshardingCoordinator::_initializeAllRecipients(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    invariant(_coordinatorDoc.getState() == CoordinatorStateEnum::kPreparingToDonate);
    auto opCtx = _makeOperationContext();
    resharding::tellAllRecipientsToInitialize(opCtx.get(),
                                              _getNewSession(opCtx.get()),
                                              _coordinatorDoc,
                                              _ctHolder->getStepdownToken(),
                                              executor);
}

void ReshardingCoordinator::_tellAllRecipientsToClone(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    auto opCtx = _makeOperationContext();
    // TODO (SERVER-99772): Remove failpoint.
    reshardingPauseBeforeTellingRecipientsToClone.pauseWhileSetAndNotCanceled(
        opCtx.get(), _ctHolder->getAbortToken());

    resharding::tellAllRecipientsToClone(opCtx.get(),
                                         _getNewSession(opCtx.get()),
                                         _coordinatorDoc,
                                         _ctHolder->getStepdownToken(),
                                         executor);
}

void ReshardingCoordinator::_notifyDonorsCloningComplete(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    auto opCtx = _makeOperationContext();
    ShardsvrReshardDonorRecipientsFinishedCloning cmd(_coordinatorDoc.getReshardingUUID());
    resharding::sendReshardingCommand(
        opCtx.get(),
        _getNewSession(opCtx.get()),
        cmd,
        _ctHolder->getAbortToken(),
        executor,
        resharding::extractShardIdsFromParticipantEntries(_coordinatorDoc.getDonorShards()));
}

void ReshardingCoordinator::_notifyDonorsCriticalSectionStarted(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    auto opCtx = _makeOperationContext();
    ShardsvrReshardDonorCriticalSectionStarted cmd(_coordinatorDoc.getReshardingUUID());
    resharding::sendReshardingCommand(
        opCtx.get(),
        _getNewSession(opCtx.get()),
        cmd,
        _ctHolder->getAbortToken(),
        executor,
        resharding::extractShardIdsFromParticipantEntries(_coordinatorDoc.getDonorShards()));
}

void ReshardingCoordinator::_tellAllDonorsToStartChangeStreamsMonitor(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    // The donors do not need to monitor the changes to the collection being resharded if
    // verification is not enabled.
    if (!_metadata.getPerformVerification()) {
        return;
    }

    auto opCtx = _makeOperationContext();
    resharding::tellAllDonorsToStartChangeStreamsMonitor(opCtx.get(),
                                                         _getNewSession(opCtx.get()),
                                                         _coordinatorDoc,
                                                         _ctHolder->getStepdownToken(),
                                                         executor);
}

void ReshardingCoordinator::_tellAllRecipientsCriticalSectionStarted(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    auto opCtx = _makeOperationContext();
    resharding::tellAllRecipientsCriticalSectionStarted(opCtx.get(),
                                                        _getNewSession(opCtx.get()),
                                                        _coordinatorDoc,
                                                        _ctHolder->getAbortToken(),
                                                        executor);
}

void ReshardingCoordinator::_tellAllParticipantsToCommit(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    auto opCtx = _makeOperationContext();
    reshardingPauseBeforeTellingParticipantsToCommit.pauseWhileSetAndNotCanceled(
        opCtx.get(), _ctHolder->getAbortToken());

    resharding::tellAllParticipantsToCommit(opCtx.get(),
                                            _getNewSession(opCtx.get()),
                                            _coordinatorDoc,
                                            _ctHolder->getStepdownToken(),
                                            executor);
}

void ReshardingCoordinator::_tellAllParticipantsToAbort(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor, bool isUserAborted) {
    auto opCtx = _makeOperationContext();
    resharding::tellAllParticipantsToAbort(opCtx.get(),
                                           _getNewSession(opCtx.get()),
                                           _coordinatorDoc,
                                           _ctHolder->getStepdownToken(),
                                           executor,
                                           isUserAborted);
}

void ReshardingCoordinator::_launchDonorPostCloningDeltaCollector(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    std::shared_ptr<otel::TelemetryContext> telemetryCtx) {
    if (!_metadata.getPerformVerification()) {
        return;
    }

    if (_donorDeltaCollector) {
        return;
    }

    _donorDeltaCollector = std::make_shared<ReshardingDonorPostCloningDeltaCollector>(
        _coordinatorDoc,
        _reshardingCoordinatorExternalState,
        _ctHolder->getAbortToken(),
        _cancelableOpCtxFactory->createChild());
    _donorDeltaFuture = _donorDeltaCollector->launch(
        executor,
        _startSpan(telemetryCtx,
                   otel::traces::span_names::kReshardingCoordinatorDonorPostCloningDeltaCollector),
        [metrics = _metrics.get()] { metrics->onPreCommitDonorVerificationRetry(); });
}

void ReshardingCoordinator::_launchRecipientDeltaCollector(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    std::shared_ptr<otel::TelemetryContext> telemetryCtx) {
    if (!_metadata.getPerformVerification()) {
        return;
    }

    if (_recipientDeltaCollector) {
        return;
    }

    _recipientDeltaCollector = std::make_shared<ReshardingRecipientPostCloningDeltaCollector>(
        _coordinatorDoc,
        _reshardingCoordinatorExternalState,
        _ctHolder->getAbortToken(),
        _cancelableOpCtxFactory->createChild());
    _recipientDeltaFuture = _recipientDeltaCollector->launch(
        executor,
        _startSpan(
            telemetryCtx,
            otel::traces::span_names::kReshardingCoordinatorRecipientPostCloningDeltaCollector),
        [metrics = _metrics.get()] { metrics->onPreCommitRecipientVerificationRetry(); });
}

void ReshardingCoordinator::_updateChunkImbalanceMetrics(const NamespaceString& nss) {
    auto cancellableOpCtx = _makeOperationContext();
    auto opCtx = cancellableOpCtx.get();

    try {
        const auto routingInfo = uassertStatusOK(
            RoutingInformationCache::get(opCtx)->getCollectionPlacementInfoWithRefresh(opCtx, nss));

        const auto catalogClient = ShardingCatalogManager::get(opCtx)->localCatalogClient();
        const auto collectionZones =
            uassertStatusOK(catalogClient->getTagsForCollection(opCtx, nss));

        const auto& keyPattern = routingInfo.getShardKeyPattern().getKeyPattern();

        ZoneInfo zoneInfo;
        for (const auto& tag : collectionZones) {
            // Use makeUpperInclusive=true when zone max is all-MaxKey.
            uassertStatusOK(zoneInfo.addRangeToZone(
                ZoneRange(keyPattern.extendRangeBound(tag.getMinKey(), false),
                          keyPattern.extendRangeBound(tag.getMaxKey(),
                                                      keyPattern.isGlobalMax(tag.getMaxKey())),
                          tag.getTag())));
        }

        const auto allShardsWithOpTime =
            catalogClient->getAllShards(opCtx, repl::ReadConcernArgs::kLocal);

        auto imbalanceCount =
            getMaxChunkImbalanceCount(routingInfo, allShardsWithOpTime.value, zoneInfo);

        _metrics->setLastOpEndingChunkImbalance(imbalanceCount);
    } catch (const DBException& ex) {
        LOGV2_WARNING(5543000,
                      "Encountered error while trying to update resharding chunk imbalance metrics",
                      logAttrs(nss),
                      "error"_attr = redact(ex.toStatus()));
    }
}

void ReshardingCoordinator::_logStatsOnCompletion(bool success) {
    // An instance recovered from a kQuiesced document did not run the operation, so the primary
    // that did has already logged its outcome.
    if (_isRecoveryInQuiesce) {
        return;
    }

    BSONObjBuilder builder;
    BSONObjBuilder statsBuilder;
    BSONObjBuilder totalsBuilder;
    BSONObjBuilder criticalSectionBuilder;
    builder.append("uuid", _coordinatorDoc.getReshardingUUID().toBSON());
    if (const auto& userUuid = _coordinatorDoc.getUserReshardingUUID()) {
        builder.append("userSuppliedUUID", userUuid->toBSON());
    }
    builder.append("status", success ? "success" : "failed");
    if (!success) {
        if (const auto& abortReason = _coordinatorDoc.getAbortReason()) {
            builder.append("failureReason", *abortReason);
        }
    }
    statsBuilder.append("ns", toStringForLogging(_coordinatorDoc.getSourceNss()));
    statsBuilder.append("provenance",
                        idl::serialize(_coordinatorDoc.getProvenance().value_or(
                            ReshardingProvenanceEnum::kReshardCollection)));
    statsBuilder.append("sourceUUID", _coordinatorDoc.getSourceUUID().toBSON());
    if (success) {
        statsBuilder.append("newUUID", _coordinatorDoc.getReshardingUUID().toBSON());
    }
    if (_coordinatorDoc.getSourceKey()) {
        statsBuilder.append("oldShardKey", _coordinatorDoc.getSourceKey()->toString());
    }
    statsBuilder.append("newShardKey", _coordinatorDoc.getReshardingKey().toString());
    statsBuilder.append("hasExplicitZones", _coordinatorDoc.getHasExplicitZones().value_or(false));
    statsBuilder.append("hadPreExistingZones",
                        _coordinatorDoc.getHadPreExistingZones().value_or(false));
    if (_coordinatorDoc.getStartTime()) {
        auto startTime = *_coordinatorDoc.getStartTime();
        statsBuilder.append("startTime", startTime);

        auto endTime = resharding::getCurrentTime();
        statsBuilder.append("endTime", endTime);

        auto elapsedMillis = (endTime - startTime).count();
        statsBuilder.append("operationDurationMs", elapsedMillis);
    } else {
        statsBuilder.append("endTime", resharding::getCurrentTime());
    }
    _metrics->reportPhaseDurations(&totalsBuilder);

    auto numDestinationShards = 0;
    if (const auto& shardDistribution = _coordinatorDoc.getShardDistribution()) {
        std::set<ShardId> destinationShards;
        for (const auto& shardDist : *shardDistribution) {
            destinationShards.emplace(shardDist.getShard());
        }
        numDestinationShards = destinationShards.size();
    } else {
        numDestinationShards = _coordinatorDoc.getRecipientShards().size();
    }
    statsBuilder.append("numberOfSourceShards",
                        static_cast<int64_t>(_coordinatorDoc.getDonorShards().size()));
    statsBuilder.append("numberOfDestinationShards", static_cast<int64_t>(numDestinationShards));

    BSONArrayBuilder donors;
    int64_t maxDonorIndexes = 0;
    int64_t totalDocuments = 0;
    int64_t totalBytes = 0;
    int64_t totalWritesDuringCriticalSection = 0;
    for (auto donor : _coordinatorDoc.getDonorShards()) {
        BSONObjBuilder shardBuilder;
        auto& state = donor.getMutableState();
        shardBuilder.append("shardName", donor.getId());
        auto bytes = state.getBytesToClone().value_or(0);
        auto docs = state.getDocumentsToClone().value_or(0);
        shardBuilder.append("bytesToClone", bytes);
        shardBuilder.append("documentsToClone", docs);
        totalBytes += bytes;
        totalDocuments += docs;
        auto indexes = state.getIndexCount().value_or(0);
        shardBuilder.append("indexCount", indexes);
        maxDonorIndexes = std::max(maxDonorIndexes, indexes);
        if (const auto& phaseDurations = state.getPhaseDurations()) {
            shardBuilder.append("phaseDurations", *phaseDurations);
        }
        if (const auto& interval = state.getCriticalSectionInterval()) {
            shardBuilder.append("criticalSectionInterval", interval->toBSON());
        }
        auto writes = state.getWritesDuringCriticalSection().value_or(0);
        totalWritesDuringCriticalSection += writes;
        shardBuilder.append("writesDuringCriticalSection", writes);
        donors.append(shardBuilder.obj());
    }
    statsBuilder.append("donors", donors.obj());
    totalsBuilder.append("totalBytesToClone", totalBytes);
    totalsBuilder.append("totalDocumentsToClone", totalDocuments);
    totalsBuilder.append("averageDocSize", totalDocuments > 0 ? (totalBytes / totalDocuments) : 0);

    int64_t maxRecipientIndexes = 0;
    int64_t totalBytesCloned = 0;
    int64_t totalDocumentsCloned = 0;
    int64_t totalDocumentsFinal = 0;
    int64_t totalOplogsFetched = 0;
    int64_t totalOplogsApplied = 0;
    BSONArrayBuilder recipients;
    for (auto recipient : _coordinatorDoc.getRecipientShards()) {
        BSONObjBuilder shardBuilder;
        auto& state = recipient.getMutableState();
        shardBuilder.append("shardName", recipient.getId());
        auto bytes = state.getBytesCopied().value_or(0);
        // Prefer documentsFinal (cloned + delta, written after verification) and fall back to
        // totalNumDocuments fast count.
        auto docsFinal = recipient.getDocumentsFinal() ? *recipient.getDocumentsFinal()
                                                       : state.getTotalNumDocuments().value_or(0);
        auto fetched = state.getOplogFetched().value_or(0);
        auto applied = state.getOplogApplied().value_or(0);
        shardBuilder.append("bytesCloned", bytes);
        if (auto docsCloned = state.getNumDocumentsCloned()) {
            shardBuilder.append("documentsCloned", *docsCloned);
            totalDocumentsCloned += *docsCloned;
        }
        shardBuilder.append("documentsFinal", docsFinal);
        shardBuilder.append("oplogsFetched", fetched);
        shardBuilder.append("oplogsApplied", applied);
        totalBytesCloned += bytes;
        totalDocumentsFinal += docsFinal;
        totalOplogsFetched += fetched;
        totalOplogsApplied += applied;
        auto indexes = state.getNumOfIndexes().value_or(0);
        shardBuilder.append("indexCount", indexes);
        maxRecipientIndexes = std::max(maxRecipientIndexes, indexes);
        if (const auto& phaseDurations = state.getPhaseDurations()) {
            shardBuilder.append("phaseDurations", *phaseDurations);
        }
        recipients.append(shardBuilder.obj());
    }
    statsBuilder.append("recipients", recipients.obj());
    totalsBuilder.append("totalBytesCloned", totalBytesCloned);
    if (_metadata.getPerformVerification()) {
        totalsBuilder.append("totalDocumentsCloned", totalDocumentsCloned);
    }
    totalsBuilder.append("totalDocumentsFinal", totalDocumentsFinal);
    totalsBuilder.append("totalOplogsFetched", totalOplogsFetched);
    totalsBuilder.append("totalOplogsApplied", totalOplogsApplied);
    totalsBuilder.append("maxDonorIndexes", maxDonorIndexes);
    totalsBuilder.append("maxRecipientIndexes", maxRecipientIndexes);
    totalsBuilder.append("numberOfIndexesDelta", maxRecipientIndexes - maxDonorIndexes);
    statsBuilder.append("totals", totalsBuilder.obj());

    bool hadCriticalSection = false;
    if (auto criticalSectionInterval =
            _metrics->getIntervalFor(resharding_metrics::TimedPhase::kCriticalSection)) {
        criticalSectionBuilder.append("interval", criticalSectionInterval->toBSON());
        hadCriticalSection = true;
    }
    if (auto expiration = _coordinatorDoc.getCriticalSectionExpiresAt()) {
        criticalSectionBuilder.append("expiration", *expiration);
        hadCriticalSection = true;
    }
    if (hadCriticalSection) {
        criticalSectionBuilder.append("totalWritesDuringCriticalSection",
                                      totalWritesDuringCriticalSection);
        statsBuilder.append("criticalSection", criticalSectionBuilder.obj());
    }

    if (_metadata.getPerformVerification()) {
        statsBuilder.append("validation", _buildValidationStats());
    }

    builder.append("statistics", statsBuilder.obj());
    if ((_coordinatorDoc.getState() == CoordinatorStateEnum::kDone ||
         _coordinatorDoc.getState() == CoordinatorStateEnum::kQuiesced) &&
        !_originalReshardingStatus.has_value()) {
        LOGV2(7763800, "Resharding complete", "info"_attr = builder.obj());
        return;
    }

    LOGV2(10764500, "Resharding coordinator terminated", "info"_attr = builder.obj());
}

BSONObj ReshardingCoordinator::_buildValidationStats() const {
    auto buildPhase = [&](std::string_view donorKey,
                          std::string_view recipientKey,
                          auto getDonorCount,
                          auto getRecipientCount) {
        BSONObjBuilder b;
        int64_t donorTotal = 0;
        for (const auto& donor : _coordinatorDoc.getDonorShards()) {
            auto val = getDonorCount(donor);
            if (!val) {
                b.append("outcome", "incomplete");
                return b.obj();
            }
            donorTotal += *val;
        }

        int64_t recipientTotal = 0;
        for (const auto& recipient : _coordinatorDoc.getRecipientShards()) {
            auto val = getRecipientCount(recipient);
            if (!val) {
                b.append("outcome", "incomplete");
                return b.obj();
            }
            recipientTotal += *val;
        }

        b.append(donorKey, donorTotal);
        b.append(recipientKey, recipientTotal);
        b.append("outcome", donorTotal == recipientTotal ? "success" : "mismatch");
        return b.obj();
    };

    BSONObjBuilder b;
    b.append("clonedDocumentCount",
             buildPhase(
                 "documentsToCopy",
                 "documentsCloned",
                 [](const auto& d) { return d.getDocumentsToCopy(); },
                 [](const auto& r) { return r.getMutableState().getNumDocumentsCloned(); }));
    b.append("finalDocumentCount",
             buildPhase(
                 "sourceDocumentCount",
                 "reshardedDocumentCount",
                 [](const auto& d) { return d.getDocumentsFinal(); },
                 [](const auto& r) { return r.getDocumentsFinal(); }));
    return b.obj();
}

const ShardId& ReshardingCoordinator::_getChangeStreamNotifierShardId() const {
    // Change stream readers expect to receive pre & post commit event notifications
    // from one of the shards holding data before the beginning of the resharding.
    return _coordinatorDoc.getDonorShards().front().getId();
}

otel::traces::Span ReshardingCoordinator::_startSpan(
    std::shared_ptr<otel::TelemetryContext> telemetryCtx, otel::traces::SpanName spanName) {
    auto span = otel::traces::Span::start(telemetryCtx, spanName);
    TRACING_SPAN_ATTR(span, "reshardingUUID", _coordinatorDoc.getReshardingUUID().toString());
    return span;
}
#endif  // RESHARDING_COORDINATOR_PART_4

}  // namespace mongo
#undef MONGO_LOGV2_DEFAULT_COMPONENT
