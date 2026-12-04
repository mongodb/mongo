// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/s/resharding/resharding_recipient_service.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/cancelable_operation_context.h"
#include "mongo/db/client.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/global_catalog/ddl/notify_sharding_event_gen.h"
#include "mongo/db/global_catalog/ddl/shard_key_util.h"
#include "mongo/db/global_catalog/ddl/sharding_recovery_service.h"
#include "mongo/db/global_catalog/shard_key_pattern.h"
#include "mongo/db/global_catalog/sharding_catalog_client.h"
#include "mongo/db/index_builds/commit_quorum_options.h"
#include "mongo/db/index_builds/index_builds_coordinator.h"
#include "mongo/db/index_builds/primary_driven/enabled.h"
#include "mongo/db/index_builds/repl_index_build_state.h"
#include "mongo/db/keypattern.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/op_observer/op_observer_util.h"
#include "mongo/db/persistent_task_store.h"
#include "mongo/db/query/collation/collation_spec.h"
#include "mongo/db/query/write_ops/delete.h"
#include "mongo/db/repl/change_stream_oplog_notification.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/repl/repl_client_info.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/wait_for_majority_service.h"
#include "mongo/db/router_role/routing_cache/catalog_cache.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/s/migration_destination_manager.h"
#include "mongo/db/s/resharding/coordinator_document_gen.h"
#include "mongo/db/s/resharding/resharding_data_copy_util.h"
#include "mongo/db/s/resharding/resharding_donor_recipient_common.h"
#include "mongo/db/s/resharding/resharding_future_util.h"
#include "mongo/db/s/resharding/resharding_metrics_helpers.h"
#include "mongo/db/s/resharding/resharding_oplog_applier_metrics.h"
#include "mongo/db/s/resharding/resharding_oplog_applier_progress_gen.h"
#include "mongo/db/s/resharding/resharding_oplog_fetcher_progress_gen.h"
#include "mongo/db/s/resharding/resharding_promise_util.h"
#include "mongo/db/s/resharding/resharding_recipient_service_external_state.h"
#include "mongo/db/s/resharding/resharding_runtime_server_parameters_gen.h"
#include "mongo/db/s/resharding/resharding_startup_server_parameters_gen.h"
#include "mongo/db/s/resharding/resharding_util.h"
#include "mongo/db/scoped_read_concern.h"
#include "mongo/db/server_options.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/shard_catalog/commit_collection_metadata_locally.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/db/shard_role/shard_catalog/list_indexes.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/sharding_environment/sharding_feature_flags_gen.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/storage_parameters_gen.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/topology/sharding_state.h"
#include "mongo/db/topology/user_write_block/user_write_block_bypass.h"
#include "mongo/db/versioning_protocol/database_version.h"
#include "mongo/db/versioning_protocol/shard_version.h"
#include "mongo/db/write_concern_options.h"
#include "mongo/executor/task_executor.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/otel/traces/span/span_names.h"
#include "mongo/otel/traces/telemetry_context_serialization.h"
#include "mongo/s/resharding/common_types_gen.h"
#include "mongo/s/resharding/resharding_feature_flag_gen.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/cancellation.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/concurrency/with_lock.h"
#include "mongo/util/decorable.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/future_util.h"
#include "mongo/util/out_of_line_executor.h"
#include "mongo/util/str.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <string_view>

#include <absl/container/node_hash_map.h>
#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kResharding

namespace mongo {
using namespace std::literals::string_view_literals;

MONGO_FAIL_POINT_DEFINE(removeRecipientDocFailpoint);
MONGO_FAIL_POINT_DEFINE(reshardingPauseRecipientBeforeCloning);
MONGO_FAIL_POINT_DEFINE(reshardingPauseRecipientDuringCloning);
MONGO_FAIL_POINT_DEFINE(reshardingPauseRecipientBeforeOplogApplication);
MONGO_FAIL_POINT_DEFINE(reshardingPauseRecipientDuringOplogApplication);
MONGO_FAIL_POINT_DEFINE(reshardingOpCtxKilledWhileRestoringMetrics);
MONGO_FAIL_POINT_DEFINE(reshardingRecipientFailsAfterTransitionToCloning);
MONGO_FAIL_POINT_DEFINE(reshardingPauseRecipientBeforeBuildingIndex);
MONGO_FAIL_POINT_DEFINE(reshardingPauseRecipientBeforeWaitingForCriticalSection);
MONGO_FAIL_POINT_DEFINE(reshardingPauseRecipientBeforeEnteringStrictConsistency);
MONGO_FAIL_POINT_DEFINE(reshardingPauseRecipientBeforeTransitionToCreateCollection);
MONGO_FAIL_POINT_DEFINE(reshardingRecipientFailInPhase);
MONGO_FAIL_POINT_DEFINE(reshardingPauseRecipientBeforeCleanup);
MONGO_FAIL_POINT_DEFINE(reshardingPauseRecipientInAbortBeforePromiseSet);
MONGO_FAIL_POINT_DEFINE(reshardingSkipWriteStrictConsistencyOplog);
MONGO_FAIL_POINT_DEFINE(reshardingRecipientFailsUpdatingChangeStreamsMonitorProgress);

namespace {

const WriteConcernOptions kNoWaitWriteConcern{1, WriteConcernOptions::SyncMode::UNSET, Seconds(0)};

namespace span_names = otel::traces::span_names;
using resharding::ensureFulfilledPromise;

auto makeCancelState(const RecipientShardContext& recipientCtx) {
    primary_only_service_helpers::CancelState cancelState;
    if (recipientCtx.getState() == RecipientStateEnum::kDone && recipientCtx.getAbortReason()) {
        cancelState.abort();
    }
    return cancelState;
}

using resharding_metrics::getIntervalEndFieldName;
using resharding_metrics::getIntervalStartFieldName;
using DocT = ReshardingRecipientDocument;
const auto metricsPrefix = resharding_metrics::getMetricsPrefix<DocT>();

void buildStateDocumentCloneMetricsForUpdate(BSONObjBuilder& bob, Date_t timestamp) {
    bob.append(getIntervalStartFieldName<DocT>(ReshardingRecipientMetrics::kDocumentCopyFieldName),
               timestamp);
}

void buildStateDocumentBuildingIndexMetricsForUpdate(BSONObjBuilder& bob, Date_t timestamp) {
    bob.append(getIntervalEndFieldName<DocT>(ReshardingRecipientMetrics::kDocumentCopyFieldName),
               timestamp);
    bob.append(
        getIntervalStartFieldName<DocT>(ReshardingRecipientMetrics::kIndexBuildTimeFieldName),
        timestamp);
}

void buildStateDocumentApplyMetricsForUpdate(BSONObjBuilder& bob,
                                             const RecipientShardContext& recipientCtx,
                                             ReshardingMetrics* metrics,
                                             Date_t timestamp) {
    bob.append(getIntervalEndFieldName<DocT>(ReshardingRecipientMetrics::kIndexBuildTimeFieldName),
               timestamp);
    bob.append(
        getIntervalStartFieldName<DocT>(ReshardingRecipientMetrics::kOplogApplicationFieldName),
        timestamp);

    bob.append(metricsPrefix +
                   std::string{ReshardingRecipientMetrics::kFinalDocumentsCopiedCountFieldName},
               recipientCtx.getNumDocumentsCloned() ? *recipientCtx.getNumDocumentsCloned()
                                                    : metrics->getDocumentsProcessedCount());
    bob.append(metricsPrefix +
                   std::string{ReshardingRecipientMetrics::kFinalBytesCopiedCountFieldName},
               recipientCtx.getTotalDocumentSize() ? *recipientCtx.getTotalDocumentSize()
                                                   : metrics->getBytesWrittenCount());
}

void buildStateDocumentStrictConsistencyMetricsForUpdate(BSONObjBuilder& bob, Date_t timestamp) {
    bob.append(
        getIntervalEndFieldName<DocT>(ReshardingRecipientMetrics::kOplogApplicationFieldName),
        timestamp);
}

void buildStateDocumentMetricsForUpdate(BSONObjBuilder& bob,
                                        const RecipientShardContext& newRecipientCtx,
                                        ReshardingMetrics* metrics,
                                        Date_t timestamp) {
    switch (newRecipientCtx.getState()) {
        case RecipientStateEnum::kCloning:
            buildStateDocumentCloneMetricsForUpdate(bob, timestamp);
            return;
        case RecipientStateEnum::kBuildingIndex:
            buildStateDocumentBuildingIndexMetricsForUpdate(bob, timestamp);
            return;
        case RecipientStateEnum::kApplying:
            buildStateDocumentApplyMetricsForUpdate(bob, newRecipientCtx, metrics, timestamp);
            return;
        case RecipientStateEnum::kStrictConsistency:
            buildStateDocumentStrictConsistencyMetricsForUpdate(bob, timestamp);
            return;
        default:
            return;
    }
}

void setMeticsAfterWrite(ReshardingMetrics* metrics,
                         RecipientStateEnum newState,
                         Date_t timestamp) {
    switch (newState) {
        case RecipientStateEnum::kCloning:
            metrics->setStartFor(ReshardingMetrics::TimedPhase::kCloning, timestamp);
            return;
        case RecipientStateEnum::kBuildingIndex:
            metrics->setEndFor(ReshardingMetrics::TimedPhase::kCloning, timestamp);
            metrics->setStartFor(ReshardingMetrics::TimedPhase::kBuildingIndex, timestamp);
            return;
        case RecipientStateEnum::kApplying:
            metrics->setEndFor(ReshardingMetrics::TimedPhase::kBuildingIndex, timestamp);
            metrics->setStartFor(ReshardingMetrics::TimedPhase::kApplying, timestamp);
            return;
        case RecipientStateEnum::kStrictConsistency:
            metrics->setEndFor(ReshardingMetrics::TimedPhase::kApplying, timestamp);
            metrics->setStartFor(ReshardingMetrics::TimedPhase::kStrictConsistency, timestamp);
            return;
        default:
            return;
    }
}

unsigned getMaxReplicationLagSecondsBeforeBuildingIndexes() {
    return resharding::gReshardingMaxReplicationLagSecondsBeforeBuildingIndexes.load();
}

bool containsNonIdIndex(const std::vector<BSONObj>& indexSpecs) {
    for (const auto& indexSpec : indexSpecs) {
        BSONObj key = indexSpec.getObjectField("key");
        if (key.nFields() > 1 || key.firstElementFieldName() != "_id"sv) {
            return true;
        }
    }
    return false;
}

}  // namespace

ReshardingRecipientService::RecipientStateMachine::~RecipientStateMachine() = default;

auto ReshardingRecipientService::getThreadPoolLimits() const -> ThreadPoolLimits {
    return {.maxThreads =
                static_cast<size_t>(resharding::gReshardingRecipientServiceMaxThreadCount)};
}

std::unique_ptr<repl::PrimaryOnlyServiceExecutionResource>
ReshardingRecipientService::makeExecutionResource() const {
    return std::make_unique<repl::PerInstanceExecutionResource>(
        static_cast<size_t>(resharding::gReshardingRecipientServiceMaxThreadCount));
}

std::shared_ptr<repl::PrimaryOnlyService::Instance> ReshardingRecipientService::constructInstance(
    BSONObj initialState) {
    return std::make_shared<RecipientStateMachine>(
        this,
        ReshardingRecipientDocument::parse(initialState, IDLParserContext{"RecipientStateMachine"}),
        std::make_unique<RecipientStateMachineExternalStateImpl>(),
        _serviceContext);
}

void ReshardingRecipientService::stepDown_forTest() {
    LOGV2(12755404, "Performing resharding recipient service stepdown for test");
    onStepDown_forTest();
}

void ReshardingRecipientService::stepUp_forTest() {
    LOGV2(12755405, "Performing resharding recipient service stepup for test");
    onStepUp_forTest();
}

ReshardingRecipientService::RecipientStateMachine::RecipientStateMachine(
    const ReshardingRecipientService* recipientService,
    const ReshardingRecipientDocument& recipientDoc,
    std::unique_ptr<RecipientStateMachineExternalState> externalState,
    ServiceContext* serviceContext)
    : repl::PrimaryOnlyService::TypedInstance<RecipientStateMachine>(),
      _recipientService{recipientService},
      _serviceContext(serviceContext),
      _metrics{ReshardingMetrics::initializeFrom(recipientDoc, _serviceContext)},
      _metadata{recipientDoc.getCommonReshardingMetadata()},
      _forwardableOpMetadata{
          _metadata.getForwardableOpMetadata().map([](const ForwardableOperationMetadata& f) {
              return f.withVersionContextPropagation_UNSAFE();
          })},
      _minimumOperationDuration{Milliseconds{recipientDoc.getMinimumOperationDurationMillis()}},
      _oplogBatchTaskCount{recipientDoc.getOplogBatchTaskCount()},
      _skipCloningAndApplying{recipientDoc.getSkipCloningAndApplying().value_or(false)},
      _skipCloning{recipientDoc.getSkipCloning().value_or(false)},
      _skipBuildingIndexes{recipientDoc.getSkipBuildingIndexes().value_or(false)},
      _storeOplogFetcherProgress{recipientDoc.getStoreOplogFetcherProgress().value_or(false)},
      _relaxed{recipientDoc.getRelaxed()},
      _recipientCtx{recipientDoc.getMutableState()},
      _changeStreamsMonitorCtx{recipientDoc.getChangeStreamsMonitor()},
      _donorShards{recipientDoc.getDonorShards()},
      _cloneTimestamp{recipientDoc.getCloneTimestamp()},
      _externalState{std::move(externalState)},
      _startConfigTxnCloneAt{recipientDoc.getStartConfigTxnCloneTime()},
      _markKilledExecutor{resharding::makeThreadPoolForMarkKilledExecutor(
          "RecipientStateMachineCancelableOpCtxPool")},
      _cancelState(makeCancelState(_recipientCtx)),
      _critSecReason(BSON("command"
                          << "resharding_recipient"
                          << "collection"
                          << NamespaceStringUtil::serialize(_metadata.getSourceNss(),
                                                            SerializationContext::stateDefault()))),
      _isAlsoDonor([&]() {
          auto myShardId = _externalState->myShardId(_serviceContext);
          return std::find_if(_donorShards.begin(),
                              _donorShards.end(),
                              [&](const DonorShardFetchTimestamp& donor) {
                                  return donor.getShardId() == myShardId;
                              }) != _donorShards.end();
      }()) {
    invariant(_externalState);
    _metrics->onStateTransition(boost::none, _recipientCtx.getState());
    _fulfillPromisesOnStepup(recipientDoc);

    if (_changeStreamsMonitorCtx) {
        invariant(_metadata.getPerformVerification());

        if (_changeStreamsMonitorCtx->getCompleted()) {
            std::lock_guard<std::mutex> lk(_mutex);
            ensureFulfilledPromise(lk, _changeStreamsMonitorStarted);
            ensureFulfilledPromise(
                lk, _changeStreamsMonitorCompleted, _changeStreamsMonitorCtx->getDocumentsDelta());
        }
    }
}

CancelableOperationContext ReshardingRecipientService::RecipientStateMachine::_makeOperationContext(
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) const {
    auto state = [this] {
        std::lock_guard<std::mutex> lk(_mutex);
        return _recipientCtx.getState();
    }();
    return resharding::makeReshardingOperationContext(
        *factory, state >= RecipientStateEnum::kApplying, _forwardableOpMetadata);
}

ExecutorFuture<void>
ReshardingRecipientService::RecipientStateMachine::_runUntilStrictConsistencyOrErrored(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    std::shared_ptr<otel::TelemetryContext> telemetryCtx) {
    return _retryingCancelableOpCtxFactory
        ->withAutomaticRetryExtending(
            [this, executor, telemetryCtx = telemetryCtx->clone()](auto factory) {
                return ExecutorFuture(**executor)
                    .then([this,
                           executor,
                           factory,
                           telemetryCtx = telemetryCtx->clone()]() mutable {
                        auto span = _startSpan(
                            telemetryCtx,
                            span_names::
                                kReshardingRecipientAwaitAllDonorsPreparedToDonateThenTransitionToCreatingCollection);
                        return _awaitAllDonorsPreparedToDonateThenTransitionToCreatingCollection(
                            executor, factory);
                    })
                    .then([this, factory, telemetryCtx = telemetryCtx->clone()]() mutable {
                        auto span = _startSpan(
                            telemetryCtx,
                            span_names::
                                kReshardingRecipientCreateTemporaryReshardingCollectionThenTransitionToCloning);
                        _createTemporaryReshardingCollectionThenTransitionToCloning(factory);
                    })
                    .then(
                        [this, executor, factory, telemetryCtx = telemetryCtx->clone()]() mutable {
                            auto span = _startSpan(
                                telemetryCtx,
                                span_names::kReshardingRecipientCloneThenTransitionToBuildingIndex);
                            return _cloneThenTransitionToBuildingIndex(executor, factory);
                        })
                    .then(
                        [this, executor, factory, telemetryCtx = telemetryCtx->clone()]() mutable {
                            auto span = _startSpan(
                                telemetryCtx,
                                span_names::kReshardingRecipientBuildIndexThenTransitionToApplying);
                            return _buildIndexThenTransitionToApplying(executor, factory);
                        })
                    .then(
                        [this, executor, factory, telemetryCtx = telemetryCtx->clone()]() mutable {
                            auto span = _startSpan(
                                telemetryCtx,
                                span_names::kReshardingRecipientCreateAndStartChangeStreamsMonitor);
                            return _createAndStartChangeStreamsMonitor(executor, factory);
                        })
                    .then([this,
                           executor,
                           factory,
                           telemetryCtx = telemetryCtx->clone()]() mutable {
                        auto span = _startSpan(
                            telemetryCtx,
                            span_names::
                                kReshardingRecipientAwaitAllDonorsBlockingWritesThenTransitionToStrictConsistency);
                        return _awaitAllDonorsBlockingWritesThenTransitionToStrictConsistency(
                            executor, factory);
                    });
            },
            resharding::kRetryabilityPredicateReplicaSetWritesBlocked)
        .onTransientError([this](const Status& status) {
            if (status == ErrorCodes::ReplicaSetWritesBlocked) {
                if (resharding::shouldLogWriteBlockWarning(_lastWriteBlockWarningAt)) {
                    LOGV2_WARNING(12818900,
                                  "Resharding recipient is paused because writes to this replica "
                                  "set are currently blocked; it will keep retrying until the "
                                  "write block is disabled or the operation is aborted",
                                  "reshardingUUID"_attr = _metadata.getReshardingUUID(),
                                  "error"_attr = redact(status));
                }
                return;
            }
            LOGV2(5551100,
                  "Recipient _runUntilStrictConsistencyOrErrored encountered transient error",
                  "error"_attr = redact(status));
        })
        .onUnrecoverableError([](const Status& status) {
            LOGV2(10568800,
                  "Recipient _runUntilStrictConsistencyOrErrored encountered unrecoverable error",
                  "error"_attr = redact(status));
        })
        .runOn(**executor, _cancelState.getAbortOrStepdownToken())
        .onError([this, executor](Status status) {
            if (_cancelState.isAbortedOrSteppingDown()) {
                return ExecutorFuture<void>(**executor, status);
            }

            LOGV2(4956500,
                  "Resharding operation recipient state machine failed",
                  logAttrs(_metadata.getSourceNss()),
                  "reshardingUUID"_attr = _metadata.getReshardingUUID(),
                  "error"_attr = redact(status));

            {
                std::lock_guard<std::mutex> lk(_mutex);
                ensureFulfilledPromise(lk, _changeStreamsMonitorStarted, status);
                ensureFulfilledPromise(lk, _changeStreamsMonitorCompleted, status);
            }

            return _retryingCancelableOpCtxFactory
                ->withAutomaticRetry([this, status](auto factory) {
                    // It is illegal to transition into kError if the state has already surpassed
                    // kStrictConsistency.
                    invariant(_recipientCtx.getState() < RecipientStateEnum::kStrictConsistency);
                    _transitionToError(status, factory);

                    // Intentionally swallow the error - by transitioning to kError, the
                    // recipient effectively recovers from encountering the error and
                    // should continue running in the future chain.
                })
                .onTransientError([](const Status& status) {
                    LOGV2(5551104,
                          "Recipient _runUntilStrictConsistencyOrErrored encountered transient "
                          "error while transitioning to state kError",
                          "error"_attr = redact(status));
                })
                .onUnrecoverableError([](const Status& status) {
                    LOGV2(10494606,
                          "Recipient _runUntilStrictConsistencyOrErrored encountered unrecoverable "
                          "error while transitioning to state kError",
                          "error"_attr = redact(status));
                })
                .runOn(**executor, _cancelState.getAbortOrStepdownToken());
        })
        .then([this] {
            // The recipient is done with all local transitions until the coordinator makes its
            // decision.
            std::lock_guard<std::mutex> lk(_mutex);
            tassert(12727500,
                    "Recipient state must be at least kError upon completion of "
                    "_runUntilStrictConsistencyOrErrored",
                    _recipientCtx.getState() >= RecipientStateEnum::kError);
        });
}

ExecutorFuture<void>
ReshardingRecipientService::RecipientStateMachine::_notifyCoordinatorAndAwaitDecision(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    if (_recipientCtx.getState() > RecipientStateEnum::kStrictConsistency) {
        // The recipient has progressed past the point where it needs to update the coordinator in
        // order for the coordinator to make its decision.
        return ExecutorFuture(**executor);
    }

    return _retryingCancelableOpCtxFactory
        ->withAutomaticRetry([this, executor](auto factory) {
            auto opCtx = _makeOperationContext(factory);
            _updateContextMetrics(opCtx.get());
            return _updateCoordinator(opCtx.get(), executor, factory);
        })
        .onTransientError([](const Status& status) {
            LOGV2(5551102,
                  "Transient error while notifying coordinator of recipient state for the "
                  "coordinator's decision",
                  "error"_attr = redact(status));
        })
        .onUnrecoverableError([](const Status& status) {
            LOGV2(10494607,
                  "Unrecoverable error while notifying coordinator of recipient state for the "
                  "coordinator's decision",
                  "error"_attr = redact(status));
        })
        .runOn(**executor, _cancelState.getAbortOrStepdownToken())
        .then([this] {
            return future_util::withCancellation(_promises.getCoordinatorCommittedFuture(),
                                                 _cancelState.getAbortOrStepdownToken());
        });
}

ExecutorFuture<void> ReshardingRecipientService::RecipientStateMachine::_finishReshardingOperation(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    return _finishOperationFactory
        ->withAutomaticRetry([this, executor](auto factory) {
            return ExecutorFuture<void>(**executor)
                .then([this, executor, factory] {
                    if (_cancelState.isAbortedOrSteppingDown()) {
                        return future_util::withCancellation(
                                   _dataReplicationQuiesced.thenRunOn(**executor),
                                   _cancelState.getStepdownToken())
                            .thenRunOn(**executor)
                            .onError([](Status status) {
                                // Wait for all of the data replication components to halt. We
                                // ignore any errors because resharding is known to have failed
                                // already.
                                return Status::OK();
                            });
                    } else {
                        _renameTemporaryReshardingCollection(factory);
                        return ExecutorFuture<void>(**executor, Status::OK());
                    }
                })
                .then([this, factory] {
                    auto opCtx = _makeOperationContext(factory);
                    _updateContextMetrics(opCtx.get());
                })
                .then([this, factory] {
                    // It is safe to drop the oplog collections once either (1) the
                    // collection is renamed or (2) the operation is aborting.
                    invariant(_recipientCtx.getState() >= RecipientStateEnum::kStrictConsistency ||
                              _cancelState.isAbortedOrSteppingDown());
                    _cleanupReshardingCollections(factory);
                })
                .then([this, factory] {
                    if (_recipientCtx.getState() != RecipientStateEnum::kDone) {
                        // If a failover occured before removing the recipient document, the
                        // recipient could already be in state done.
                        _transitionToDone(factory);
                    }

                    if (!_isAlsoDonor) {
                        auto opCtx = _makeOperationContext(factory);

                        bool mustClearCollectionMetadata =
                            _metadata.getAuthoritativeMetadataAccessLevel() ==
                            ReshardingAuthoritativeMetadataAccessLevelEnum::kNone;

                        if (mustClearCollectionMetadata) {
                            _externalState->clearCollectionMetadataOnTempReshardingCollection(
                                opCtx.get(), _metadata.getTempReshardingNss());
                        }

                        auto customAction =
                            [&]() -> std::unique_ptr<
                                      ShardingRecoveryService::BeforeReleasingCustomAction> {
                            if (mustClearCollectionMetadata) {
                                return std::make_unique<
                                    ShardingRecoveryService::FilteringMetadataClearer>();
                            } else {
                                return std::make_unique<ShardingRecoveryService::NoCustomAction>();
                            }
                        }();

                        ShardingRecoveryService::get(opCtx.get())
                            ->releaseRecoverableCriticalSection(
                                opCtx.get(),
                                _metadata.getSourceNss(),
                                _critSecReason,
                                ShardingCatalogClient::writeConcernLocalHavingUpstreamWaiter(),
                                *customAction);

                        // If for any reason the operation got aborted while the critical section is
                        // held and the release in resharding::withCriticalSectionForTempCollection
                        // fails then we force a release of the critical section for the temp
                        // collection here.
                        ShardingRecoveryService::get(opCtx.get())
                            ->releaseRecoverableCriticalSection(
                                opCtx.get(),
                                _metadata.getTempReshardingNss(),
                                _critSecReason,
                                ShardingCatalogClient::writeConcernLocalHavingUpstreamWaiter(),
                                *customAction,
                                /*throwIfReasonDiffers=*/false);
                    }
                })
                .then([this, executor, factory] {
                    auto opCtx = _makeOperationContext(factory);
                    return _updateCoordinator(opCtx.get(), executor, factory);
                })
                .then([this, factory] {
                    {
                        auto opCtx = _makeOperationContext(factory);
                        removeRecipientDocFailpoint.pauseWhileSet(opCtx.get());
                    }
                    _removeRecipientDocument(factory);
                });
        })
        .onTransientError([](const Status& status) {
            LOGV2(5551103,
                  "Transient error while finishing resharding operation",
                  "error"_attr = redact(status));
        })
        .onUnrecoverableError([](const Status& status) {})
        .runOn(**executor, _cancelState.getStepdownToken());
}

ExecutorFuture<void> ReshardingRecipientService::RecipientStateMachine::_runMandatoryCleanup(
    Status status) {
    if (_dataReplication) {
        // We explicitly shut down the ReshardingDataReplication executors because waiting on the
        // _dataReplicationQuiesced future may not do this automatically if the scoped task
        // executor was already shut down.
        _dataReplication->shutdown();
    }

    return _dataReplicationQuiesced.thenRunOn(_recipientService->getInstanceCleanupExecutor())
        .onCompletion([this, self = shared_from_this()](Status dataReplicationStatus) {
            if (_dataReplication) {
                // Only call join after _dataReplicationQuiesced is ready
                // to avoid blocking the cleanup executor.
                _dataReplication->join();
            }
            return dataReplicationStatus;
        })
        .then([this, self = shared_from_this()] {
            if (_changeStreamsMonitor) {
                LOGV2(9858304, "Waiting for the change streams monitor to clean up");
            }
            return _changeStreamsMonitorQuiesced.thenRunOn(
                _recipientService->getInstanceCleanupExecutor());
        })
        .onCompletion([this, self = shared_from_this(), outerStatus = status](
                          Status changeStreamsMonitorStatus) {
            _metrics->onStateTransition(_recipientCtx.getState(), boost::none);

            // Unregister metrics early so the cumulative metrics do not continue to track these
            // metrics for the lifetime of this state machine. We have future callbacks copy shared
            // pointers to this state machine that causes it to live longer than expected, and can
            // potentially overlap with a newer instance when stepping up.
            _metrics->deregisterMetrics();

            if (!outerStatus.isOK()) {
                // If the stepdownToken was triggered, it takes priority in order to make sure that
                // the promise is set with an error that the coordinator can retry with. If it ran
                // into an unrecoverable error, it would have fasserted earlier.
                auto statusForPromise = _cancelState.isSteppingDown()
                    ? Status{ErrorCodes::InterruptedDueToReplStateChange,
                             "Resharding operation recipient state machine interrupted due to "
                             "replica set stepdown"}
                    : outerStatus;

                // Wait for all of the data replication components to halt. We ignore any data
                // replication errors because resharding is known to have failed already.
                std::lock_guard<std::mutex> lk(_mutex);

                ensureFulfilledPromise(lk, _changeStreamsMonitorStarted, statusForPromise);
                ensureFulfilledPromise(lk, _changeStreamsMonitorCompleted, statusForPromise);
                ensureFulfilledPromise(lk, _completionPromise, statusForPromise);
            }

            return outerStatus;
        });
}

SemiFuture<void> ReshardingRecipientService::RecipientStateMachine::run(
    std::shared_ptr<executor::ScopedTaskExecutor> executor,
    const CancellationToken& stepdownToken) noexcept {
    auto telemetryCtx = _metadata.getTelemetryContext()
        ? otel::traces::TelemetryContextSerializer::fromBSON(*_metadata.getTelemetryContext())
        : otel::traces::Span::createTelemetryContext();
    auto span = _startSpan(telemetryCtx, span_names::kReshardingRecipientRun);

    _cancelState.attachStepdownToken(stepdownToken);
    _markKilledExecutor->startup();
    _retryingCancelableOpCtxFactory.emplace(
        _cancelState.getAbortOrStepdownToken(),
        _markKilledExecutor,
        resharding::kRetryabilityPredicateIncludeLockTimeoutAndWriteConcern);

    _finishOperationFactory.emplace(
        _cancelState.getStepdownToken(),
        _markKilledExecutor,
        resharding::kRetryabilityPredicateIncludeLockTimeoutAndWriteConcern);

    return ExecutorFuture<void>(**executor)
        .then([this, executor] { return _startMetrics(executor); })
        .then([this, executor, telemetryCtx = telemetryCtx->clone()]() mutable {
            auto span = _startSpan(
                telemetryCtx, span_names::kReshardingRecipientRunUntilStrictConsistencyOrErrored);
            return _runUntilStrictConsistencyOrErrored(executor, telemetryCtx);
        })
        .then([this, executor, telemetryCtx = telemetryCtx->clone()]() mutable {
            auto span = _startSpan(
                telemetryCtx, span_names::kReshardingRecipientNotifyCoordinatorAndAwaitDecision);
            return _notifyCoordinatorAndAwaitDecision(executor);
        })
        .onCompletion(
            [this, executor, telemetryCtx = telemetryCtx->clone()](Status status) mutable {
                _retryingCancelableOpCtxFactory.emplace(
                    _cancelState.getAbortOrStepdownToken(),
                    _markKilledExecutor,
                    resharding::kRetryabilityPredicateIncludeLockTimeoutAndWriteConcern);
                if (_cancelState.isSteppingDown()) {
                    // Propagate any errors from the recipient stepping down.
                    return ExecutorFuture<void>(**executor, status);
                }

                if (!status.isOK() && !_cancelState.isAbortedOrSteppingDown()) {
                    // Propagate any errors from the recipient failing to notify the coordinator.
                    return ExecutorFuture<void>(**executor, status);
                }

                return ExecutorFuture(**executor);
            })
        .then([this, executor]() { return _finishReshardingOperation(executor); })
        .onError([this](Status status) {
            if (_cancelState.isSteppingDown()) {
                // The operation will continue on a new RecipientStateMachine.
                return status;
            }

            LOGV2_FATAL(5551101,
                        "Unrecoverable error occurred past the point recipient was prepared to "
                        "complete the resharding operation",
                        "error"_attr = redact(status));
        })
        .thenRunOn(_recipientService->getInstanceCleanupExecutor())
        // The shared_ptr stored in the PrimaryOnlyService's map for the ReshardingRecipientService
        // Instance is removed when the donor state document tied to the instance is deleted. It is
        // necessary to use shared_from_this() to extend the lifetime so the all earlier code can
        // safely finish executing.
        .onCompletion([this, self = shared_from_this()](Status status) {
            // On stepdown or shutdown, the _scopedExecutor may have already been shut down.
            // Everything in this function runs on the instance's cleanup executor, and will
            // execute regardless of any work on _scopedExecutor ever running.
            return _runMandatoryCleanup(status);
        })
        .semi();
}

void ReshardingRecipientService::RecipientStateMachine::interrupt(Status status) {
    std::lock_guard<std::mutex> lk(_mutex);
    if (_dataReplication) {
        _dataReplication->shutdown();
    }
    _promises.setRunnerError(lk, status);
    ensureFulfilledPromise(lk, _completionPromise, status);
}

void ReshardingRecipientService::RecipientStateMachine::prepareForCriticalSection() {
    std::lock_guard<std::mutex> lk(_mutex);
    if (_dataReplication) {
        _dataReplication->prepareForCriticalSection();
    }
}

SharedSemiFuture<void>
ReshardingRecipientService::RecipientStateMachine::awaitChangeStreamsMonitorStartedForTest() {
    if (!_metadata.getPerformVerification() || _skipCloningAndApplying) {
        return Status{
            ErrorCodes::IllegalOperation,
            "Cannot start the change streams monitor when verification is not enabled or "
            "the recipient does not need to clone any documents or fetch/apply any oplog entries."};
    }

    // coverity[missing_lock]
    return _changeStreamsMonitorStarted.getFuture();
}

SharedSemiFuture<int64_t>
ReshardingRecipientService::RecipientStateMachine::awaitChangeStreamsMonitorCompleted() {
    if (!_metadata.getPerformVerification()) {
        return Status{ErrorCodes::IllegalOperation, "Verification is not enabled."};
    }

    if (_skipCloningAndApplying) {
        // _skipCloningAndApplying recipients own no chunks after resharding, so the change streams
        // monitor is never started and there is no delta to wait for. Return 0 directly so callers
        // do not block indefinitely on a promise that will never be fulfilled.
        return SemiFuture<int64_t>::makeReady(int64_t{0}).share();
    }

    // coverity[missing_lock]
    return _changeStreamsMonitorCompleted.getFuture();
}

boost::optional<BSONObj> ReshardingRecipientService::RecipientStateMachine::reportForCurrentOp(
    MongoProcessInterface::CurrentOpConnectionsMode,
    MongoProcessInterface::CurrentOpSessionsMode) noexcept {
    auto state = [this] {
        std::lock_guard lk(_mutex);
        return _recipientCtx.getState();
    }();
    auto opCtx = cc().getOperationContext();
    invariant(opCtx);
    if (state == RecipientStateEnum::kBuildingIndex) {
        _tryFetchBuildIndexMetrics(opCtx);
    }
    auto obj = _metrics->reportForCurrentOp();
    BSONObjBuilder b(std::move(obj));
    try {
        b.append("versionContext", resharding::getVersionContext(_forwardableOpMetadata).toBSON());
    } catch (const DBException& ex) {
        LOGV2_DEBUG(13001302,
                    2,
                    "Failed to report versionContext in $currentOp",
                    "error"_attr = ex.toStatus());
    }
    return b.obj();
}

void ReshardingRecipientService::RecipientStateMachine::onCoordinatorStateAdvanced(
    CoordinatorStateEnum newState, boost::optional<CloneDetails> cloneDetails) {
    std::lock_guard<std::mutex> lk(_mutex);
    _onCoordinatorStateAdvanced(lk, newState, std::move(cloneDetails));
}

void ReshardingRecipientService::RecipientStateMachine::_onCoordinatorStateAdvanced(
    WithLock lk, CoordinatorStateEnum newState, boost::optional<CloneDetails> cloneDetails) {
    _promises.onCoordinatorStateAdvanced(lk, newState, std::move(cloneDetails));

    if (newState == CoordinatorStateEnum::kBlockingWrites) {
        if (_dataReplication) {
            _dataReplication->prepareForCriticalSection();
        }
    }
}

ExecutorFuture<void> ReshardingRecipientService::RecipientStateMachine::
    _awaitAllDonorsPreparedToDonateThenTransitionToCreatingCollection(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    if (_recipientCtx.getState() > RecipientStateEnum::kAwaitingFetchTimestamp) {
        // The invariant doesn't hold in kError or kDone, because an unrecoverable error can occur
        // before the recipient makes enough progress to transition to kAwaitingFetchTimestamp, and
        // a failover then leaves it without a clone timestamp.
        if (resharding::ableToEnterErrorFlow(_recipientCtx.getState())) {
            invariant(_cloneTimestamp);
        }
        return ExecutorFuture(**executor);
    }

    return future_util::withCancellation(_promises.getAllDonorsPreparedToDonateFuture(),
                                         _cancelState.getAbortOrStepdownToken())
        .thenRunOn(**executor)
        .then([this, executor, factory](
                  ReshardingRecipientService::RecipientStateMachine::CloneDetails cloneDetails) {
            {
                auto opCtx = _makeOperationContext(factory);
                reshardingPauseRecipientBeforeTransitionToCreateCollection.pauseWhileSet(
                    opCtx.get());
            }

            _transitionToCreatingCollection(
                cloneDetails, (*executor)->now() + _minimumOperationDuration, factory);

            _metrics->setDocumentsToProcessCounts(cloneDetails.approxDocumentsToCopy,
                                                  cloneDetails.approxBytesToCopy);
        });
}

void ReshardingRecipientService::RecipientStateMachine::
    _createTemporaryReshardingCollectionThenTransitionToCloning(
        std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    if (_recipientCtx.getState() > RecipientStateEnum::kCreatingCollection) {
        return;
    }

    {
        auto opCtx = _makeOperationContext(factory);

        _externalState->ensureTempReshardingCollectionExistsWithIndexes(
            opCtx.get(), _metadata, *_cloneTimestamp, _critSecReason);

        if (!_metadata.getProvenance() ||
            _metadata.getProvenance() == ReshardingProvenanceEnum::kReshardCollection) {
            _externalState->route(
                opCtx.get(),
                _metadata.getSourceNss(),
                "validating shard key index for reshardCollection"sv,
                [&](OperationContext* opCtx, const CollectionRoutingInfo& cri) {
                    shardkeyutil::validateShardKeyIsNotEncrypted(
                        opCtx,
                        _metadata.getSourceNss(),
                        ShardKeyPattern(_metadata.getReshardingKey()));
                    // This behavior in this phase is only used to validate whether this
                    // resharding should be permitted, we need to call
                    // validateShardKeyIndexExistsOrCreateIfPossible again in the buildIndex
                    // phase to make sure we have the indexSpecs even after restart.
                    shardkeyutil::ValidationBehaviorsReshardingBulkIndex behaviors;
                    behaviors.setOpCtxAndCloneTimestamp(opCtx, *_cloneTimestamp);

                    auto [collOptions, _] = _externalState->getCollectionOptions(
                        opCtx,
                        _metadata.getSourceNss(),
                        _metadata.getSourceUUID(),
                        *_cloneTimestamp,
                        "loading collection options to validate shard key index for resharding."sv);

                    CollectionOptions collectionOptions = uassertStatusOK(
                        CollectionOptions::parse(collOptions, CollectionOptions::parseForStorage));

                    shardkeyutil::validateShardKeyIndexExistsOrCreateIfPossible(
                        opCtx,
                        _metadata.getSourceNss(),
                        ShardKeyPattern{_metadata.getReshardingKey()},
                        CollationSpec::kSimpleSpec,
                        /*unique=*/false,
                        /*enforceUniquenessCheck=*/true,
                        behaviors,
                        /*tsOpts=*/collectionOptions.timeseries);
                });
        }

        // We add a fake 'shardCollection' notification here so that the C2C replicator can sync the
        // resharding operation to the target cluster. The only information we have is the shard
        // key, but all other fields must either be default-valued or are ignored by C2C.
        // TODO SERVER-66671: The 'createCollRequest' should include the full contents of the
        // ShardsvrCreateCollectionRequest rather than just the 'shardKey' field.
        const auto createCollRequest = BSON("shardKey" << _metadata.getReshardingKey().toBSON());
        CollectionSharded notification(
            _metadata.getTempReshardingNss(), _metadata.getReshardingUUID(), createCollRequest);
        notifyChangeStreamsOnShardCollection(opCtx.get(), notification);

        _verifyCollectionOptions(opCtx.get());
    }

    _transitionState(RecipientStateEnum::kCloning, factory);
}

void ReshardingRecipientService::RecipientStateMachine::_ensureDataReplicationStarted(
    OperationContext* opCtx,
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    const bool cloningDone =
        _recipientCtx.getState() > RecipientStateEnum::kCloning || _skipCloning;

    if (!_dataReplication) {
        invariant(_cloneTimestamp);
        _initializeShardApplierMetrics(boost::none);
        auto oplogBatchTaskCount = _oplogBatchTaskCount.value_or(
            static_cast<std::size_t>(resharding::gReshardingOplogBatchTaskCount.load()));
        auto dataReplication = _externalState->makeDataReplication(opCtx,
                                                                   _metrics.get(),
                                                                   &_applierMetricsMap,
                                                                   _metadata,
                                                                   _donorShards,
                                                                   oplogBatchTaskCount,
                                                                   *_cloneTimestamp,
                                                                   cloningDone,
                                                                   _storeOplogFetcherProgress,
                                                                   _relaxed.value_or(false));

        const auto txnCloneTime = _startConfigTxnCloneAt;
        invariant(txnCloneTime);
        _dataReplicationQuiesced =
            dataReplication
                ->runUntilStrictlyConsistent(**executor,
                                             _recipientService->getInstanceCleanupExecutor(),
                                             _cancelState.getAbortOrStepdownToken(),
                                             factory,
                                             txnCloneTime.value())
                .share();

        std::lock_guard lk(_mutex);
        _dataReplication = std::move(dataReplication);
    }

    if (_recipientCtx.getState() >= RecipientStateEnum::kApplying) {
        reshardingPauseRecipientBeforeOplogApplication.pauseWhileSet(opCtx);
        _dataReplication->startOplogApplication();
    }
}

void ReshardingRecipientService::RecipientStateMachine::_createAndStartChangeStreamsMonitor(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    // coverity[missing_lock]
    if (!_metadata.getPerformVerification() || _skipCloningAndApplying ||
        // A recipient in kError or kDone no longer needs the monitor.
        !resharding::ableToEnterErrorFlow(_recipientCtx.getState()) ||
        _changeStreamsMonitorStarted.getFuture().isReady() ||
        _changeStreamsMonitorCompleted.getFuture().isReady()) {
        return;
    }

    _createChangeStreamsMonitor(executor, factory);
    {
        std::lock_guard<std::mutex> lk(_mutex);
        ensureFulfilledPromise(lk, _changeStreamsMonitorStarted);
    }

    // Kick off the change-streams monitor await as a fire-and-forget task. It runs in the
    // background through the remainder of the resharding operation. The monitor's final change
    // event arrives after donors complete blocking writes (around the time the recipient
    // reaches strict consistency), so the chain spends most of its life waiting on a pending
    // future. The coordinator's _shardsvrReshardingRecipientFetchFinalCollectionStats command
    // reads _changeStreamsMonitorCompleted, which this background task fulfills.
    _awaitChangeStreamsMonitorCompleted(executor, factory)
        .getAsync([anchor = shared_from_this()](Status) {});
}

void ReshardingRecipientService::RecipientStateMachine::_createChangeStreamsMonitor(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    auto batchCallback = [this, factory](const auto& batch) {
        boost::optional<long long> lagSecs;
        if (auto clusterTimeSecs = batch.getResumeTokenClusterTimeSecs()) {
            auto replCoord = repl::ReplicationCoordinator::get(_serviceContext);
            auto lastCommittedSecs = replCoord->getLastCommittedOpTime().getTimestamp().getSecs();
            auto lagMs =
                Milliseconds(std::max<int64_t>(0,
                                               static_cast<int64_t>(lastCommittedSecs) -
                                                   static_cast<int64_t>(*clusterTimeSecs)) *
                             1000);
            _metrics->setChangeStreamMonitorLag(lagMs);
            lagSecs = durationCount<Seconds>(lagMs);
        }

        LOGV2(9858300,
              "Persisting change streams monitor's progress",
              "reshardingUUID"_attr = _metadata.getReshardingUUID(),
              "documentsDelta"_attr = batch.getDocumentsDelta(),
              "completed"_attr = batch.containsFinalEvent(),
              "changeStreamMonitorLagSecs"_attr = lagSecs);

        invariant(_changeStreamsMonitorCtx);
        auto newChangeStreamsCtx = *_changeStreamsMonitorCtx;
        newChangeStreamsCtx.setResumeToken(batch.getResumeToken().getOwned());
        newChangeStreamsCtx.setDocumentsDelta(newChangeStreamsCtx.getDocumentsDelta() +
                                              batch.getDocumentsDelta());
        newChangeStreamsCtx.setCompleted(batch.containsFinalEvent());

        reshardingRecipientFailsUpdatingChangeStreamsMonitorProgress.execute(
            [&](const BSONObj& data) {
                const auto& errorCode = data.getIntField("errorCode");
                uasserted(ErrorCodes::Error(errorCode),
                          "Simulating an error in recipient's changeStreamsMonitor via failpoint");
            });

        _updateRecipientDocument(newChangeStreamsCtx, factory);
    };

    _changeStreamsMonitor = std::make_shared<ReshardingChangeStreamsMonitor>(
        _metadata.getReshardingUUID(),
        _metadata.getTempReshardingNss(),
        _changeStreamsMonitorCtx->getStartAtOperationTime(),
        _changeStreamsMonitorCtx->getResumeToken(),
        batchCallback);

    LOGV2(9858301,
          "Starting the change streams monitor",
          "reshardingUUID"_attr = _metadata.getReshardingUUID());

    _changeStreamsMonitorQuiesced =
        _changeStreamsMonitor
            ->startMonitoring(**executor,
                              _recipientService->getInstanceCleanupExecutor(),
                              _cancelState.getAbortOrStepdownToken(),
                              factory)
            .share();
    _metrics->setStartFor(ReshardingMetrics::TimedPhase::kChangeStreamMonitor,
                          resharding::getCurrentTime());
}

ExecutorFuture<void>
ReshardingRecipientService::RecipientStateMachine::_awaitChangeStreamsMonitorCompleted(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    // coverity[missing_lock]
    if (!_metadata.getPerformVerification() || _skipCloningAndApplying ||
        _changeStreamsMonitorCompleted.getFuture().isReady()) {
        return ExecutorFuture(**executor);
    }

    invariant(_changeStreamsMonitor);
    return future_util::withCancellation(_changeStreamsMonitor->awaitFinalChangeEvent(),
                                         _cancelState.getAbortOrStepdownToken())
        .thenRunOn(**executor)
        .onCompletion([this, executor, factory](Status status) {
            std::lock_guard<std::mutex> lk(_mutex);
            if (status.isOK()) {
                _metrics->setEndFor(ReshardingMetrics::TimedPhase::kChangeStreamMonitor,
                                    resharding::getCurrentTime());

                LOGV2(9858302,
                      "The change streams monitor completed",
                      "reshardingUUID"_attr = _metadata.getReshardingUUID(),
                      "status"_attr = status,
                      "changeStreamMonitorTotalTimeSecs"_attr = _metrics->getElapsed<Seconds>(
                          ReshardingMetrics::TimedPhase::kChangeStreamMonitor,
                          _serviceContext->getFastClockSource()),
                      "strictConsistencyToMonitorCompletionSecs"_attr =
                          _metrics->getCrossPhaseElapsed<Seconds>(
                              ReshardingMetrics::TimedPhase::kStrictConsistency,
                              ReshardingMetrics::TimedPhase::kChangeStreamMonitor));

                ensureFulfilledPromise(lk,
                                       _changeStreamsMonitorCompleted,
                                       _changeStreamsMonitorCtx->getDocumentsDelta());
                return ExecutorFuture<void>(**executor, Status::OK());
            } else {
                if (_cancelState.isAbortedOrSteppingDown() ||
                    status.isA<ErrorCategory::NotPrimaryError>()) {
                    ensureFulfilledPromise(lk, _changeStreamsMonitorCompleted, status);
                    return ExecutorFuture<void>(**executor, Status::OK());
                }

                if (resharding::isRetryableChangeStreamsMonitorError(status)) {
                    LOGV2_WARNING(10903200,
                                  "Change streams monitor failed with retryable error, will "
                                  "recreate",
                                  "reshardingUUID"_attr = _metadata.getReshardingUUID(),
                                  "error"_attr = status);
                    return _changeStreamsMonitor->awaitCleanup()
                        .thenRunOn(**executor)
                        .then([this, executor, factory]() {
                            _createChangeStreamsMonitor(executor, factory);
                            return _awaitChangeStreamsMonitorCompleted(executor, factory);
                        });
                } else {
                    LOGV2_WARNING(10903202,
                                  "Change streams monitor failed with unrecoverable error",
                                  "reshardingUUID"_attr = _metadata.getReshardingUUID(),
                                  "error"_attr = status);
                    ensureFulfilledPromise(lk, _changeStreamsMonitorCompleted, status);
                    return ExecutorFuture<void>(**executor, status);
                }
            }
        });
}

ExecutorFuture<void>
ReshardingRecipientService::RecipientStateMachine::_cloneThenTransitionToBuildingIndex(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    if (_recipientCtx.getState() > RecipientStateEnum::kCloning) {
        return ExecutorFuture(**executor);
    }

    {
        auto opCtx = _makeOperationContext(factory);
        reshardingPauseRecipientBeforeCloning.pauseWhileSet(opCtx.get());
    }

    if (!_skipCloningAndApplying) {
        auto opCtx = _makeOperationContext(factory);
        _ensureDataReplicationStarted(opCtx.get(), executor, factory);
    }

    reshardingRecipientFailsAfterTransitionToCloning.execute([&](const BSONObj& data) {
        auto errmsg = data.getStringField("errmsg");
        uasserted(ErrorCodes::InternalError, errmsg);
    });

    {
        auto opCtx = _makeOperationContext(factory);
        reshardingPauseRecipientDuringCloning.pauseWhileSet(opCtx.get());
    }

    auto cloningFuture = [this] {
        if (_skipCloningAndApplying) {
            LOGV2(9110901,
                  "Skip cloning documents since this recipient shard is not going to own any "
                  "chunks for the collection after resharding");
            return SemiFuture<void>();
        }
        return future_util::withCancellation(_dataReplication->awaitCloningDone(),
                                             _cancelState.getAbortOrStepdownToken());
    }();

    return std::move(cloningFuture).thenRunOn(**executor).then([this, factory] {
        _transitionState(RecipientStateEnum::kBuildingIndex, factory);
    });
}

ExecutorFuture<void>
ReshardingRecipientService::RecipientStateMachine::_buildIndexThenTransitionToApplying(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    if (_recipientCtx.getState() > RecipientStateEnum::kBuildingIndex) {
        return ExecutorFuture(**executor);
    }

    if (_skipBuildingIndexes) {
        LOGV2(9110904,
              "Skip building indexes since this recipient shard is not going to own any "
              "chunks for the collection after resharding.",
              "reshardingUUID"_attr = _metadata.getReshardingUUID());
        return ExecutorFuture<void>(**executor).then([this, factory] {
            _transitionToApplying(factory);
        });
    }

    if (!_skipCloningAndApplying) {
        auto opCtx = _makeOperationContext(factory);
        _ensureDataReplicationStarted(opCtx.get(), executor, factory);
    }

    {
        auto opCtx = _makeOperationContext(factory);
        reshardingPauseRecipientBeforeBuildingIndex.pauseWhileSet(opCtx.get());
    }

    return ExecutorFuture<void>(**executor)
        .then([this, factory] {
            auto opCtx = _makeOperationContext(factory);
            // We call validateShardKeyIndexExistsOrCreateIfPossible again here in case if we
            // restarted after creatingCollection phase, whatever indexSpec we get in that
            // phase will go away.
            shardkeyutil::ValidationBehaviorsReshardingBulkIndex behaviors;
            behaviors.setOpCtxAndCloneTimestamp(opCtx.get(), *_cloneTimestamp);

            if (!_metadata.getProvenance() ||
                _metadata.getProvenance() == ReshardingProvenanceEnum::kReshardCollection) {
                auto [collOptions, _] = _externalState->getCollectionOptions(
                    opCtx.get(),
                    _metadata.getSourceNss(),
                    _metadata.getSourceUUID(),
                    *_cloneTimestamp,
                    "loading collection options to build shard key index for resharding."sv);
                CollectionOptions collectionOptions = uassertStatusOK(
                    CollectionOptions::parse(collOptions, CollectionOptions::parseForStorage));

                shardkeyutil::validateShardKeyIndexExistsOrCreateIfPossible(
                    opCtx.get(),
                    _metadata.getSourceNss(),
                    ShardKeyPattern{_metadata.getReshardingKey()},
                    CollationSpec::kSimpleSpec,
                    /*unique=*/false,
                    /*enforceUniquenessCheck=*/true,
                    behaviors,
                    /*tsOpts=*/collectionOptions.timeseries);
            }

            // Get all indexSpecs need to build.
            auto [indexSpecs, _] = _externalState->getCollectionIndexes(
                opCtx.get(),
                _metadata.getSourceNss(),
                _metadata.getSourceUUID(),
                *_cloneTimestamp,
                "loading indexes to create indexes on temporary resharding collection"sv);
            bool shardKeyIndexAdded = false;
            auto shardKeyIndexSpec = behaviors.getShardKeyIndexSpec();
            if (shardKeyIndexSpec) {
                indexSpecs.push_back(*shardKeyIndexSpec);
                shardKeyIndexAdded = true;
            }
            return std::make_pair(std::move(indexSpecs), shardKeyIndexAdded);
        })
        .then([this, executor, factory](std::pair<std::vector<BSONObj>, bool> specs) {
            auto& [indexSpecs, shardKeyIndexAdded] = specs;
            auto opCtx = _makeOperationContext(factory);
            auto& rss = rss::ReplicatedStorageService::get(opCtx.get()->getServiceContext());
            auto mustUsePrimaryDrivenIndexBuilds =
                rss.getPersistenceProvider().mustUsePrimaryDrivenIndexBuilds();

            // The index builds in resharding use the "votingMembers" commit quorum. Making each
            // recipient wait for the cloning to have replicated to all voting nodes before building
            // indexes can help reduce the chance of the nodes not being able to catch up later on
            // and reduce the performance impact on the shard. Only wait if there are indexes to
            // build, i.e. the collection has non-id indexes.
            // In the case of primary-driven index builds, there is no commit quorum that
            // necessitates waiting for secondaries to catch up, making the wait for replication
            // unnecessary.
            if (!mustUsePrimaryDrivenIndexBuilds && containsNonIdIndex(indexSpecs)) {
                LOGV2(10356603,
                      "Start waiting for replication before building indexes",
                      "reshardingUUID"_attr = _metadata.getReshardingUUID());
                return future_util::withCancellation(
                           resharding::waitForReplicationOnVotingMembers(
                               **executor,
                               _cancelState.getAbortOrStepdownToken(),
                               factory,
                               getMaxReplicationLagSecondsBeforeBuildingIndexes),
                           _cancelState.getAbortOrStepdownToken())
                    .thenRunOn(**executor)
                    .then([specs] { return specs; });
            }

            return ExecutorFuture(**executor, specs);
        })
        .then([this, executor, factory](std::pair<std::vector<BSONObj>, bool> specs) {
            auto& [indexSpecs, shardKeyIndexAdded] = specs;
            return future_util::withCancellation(
                       [this, factory, &indexSpecs] {
                           // Build all the indexes.
                           LOGV2(10356604,
                                 "Start building indexes",
                                 "reshardingUUID"_attr = _metadata.getReshardingUUID());
                           auto opCtx = _makeOperationContext(factory);

                           auto buildUUID = UUID::gen();

                           // TODO(SERVER-109664): Do not use the feature-flag to disable commit
                           // quorum for primary-driven index builds.
                           const auto isPrimaryDrivenIndexBuild =
                               index_builds::primary_driven::enabled(
                                   opCtx.get(),
                                   resharding::getVersionContext(_forwardableOpMetadata),
                                   serverGlobalParams.featureCompatibility.acquireFCVSnapshot());
                           IndexBuildsCoordinator::IndexBuildOptions indexBuildOptions{
                               // TODO(SERVER-109664): Set this to IndexBuildMethodEnum::kHybrid
                               .indexBuildMethod =
                                   (isPrimaryDrivenIndexBuild ? IndexBuildMethodEnum::kPrimaryDriven
                                                              : IndexBuildMethodEnum::kHybrid),
                               .indexBuildProtocol =
                                   (isPrimaryDrivenIndexBuild ? IndexBuildProtocol::kPrimaryDriven
                                                              : IndexBuildProtocol::kTwoPhase),
                               .commitQuorum =
                                   (isPrimaryDrivenIndexBuild
                                        ? CommitQuorumOptions(CommitQuorumOptions::kPrimarySelfVote)
                                        : CommitQuorumOptions(
                                              CommitQuorumOptions::kVotingMembers))};

                           auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
                           auto indexes =
                               toIndexBuildInfoVec(indexSpecs,
                                                   *storageEngine,
                                                   _metadata.getTempReshardingNss().dbName());
                           auto* indexBuildsCoordinator = IndexBuildsCoordinator::get(opCtx.get());
                           auto indexBuildFuture = indexBuildsCoordinator->startIndexBuild(
                               opCtx.get(),
                               _metadata.getTempReshardingNss().dbName(),
                               // When we create the collection we use the metadata resharding UUID
                               // as the collection UUID.
                               _metadata.getReshardingUUID(),
                               indexes,
                               buildUUID,
                               indexBuildOptions);
                           if (indexBuildFuture.isOK()) {
                               return indexBuildFuture.getValue();
                           } else if (indexBuildFuture == ErrorCodes::IndexBuildAlreadyInProgress ||
                                      indexBuildFuture == ErrorCodes::IndexAlreadyExists) {
                               // In case of failover, the index build could have been started by
                               // oplog applier, so we just wait those finish.
                               indexBuildsCoordinator->awaitNoIndexBuildInProgressForCollection(
                                   opCtx.get(), _metadata.getReshardingUUID());
                               return SharedSemiFuture<ReplIndexBuildState::IndexCatalogStats>(
                                   ReplIndexBuildState::IndexCatalogStats());
                           } else {
                               return uassertStatusOK(indexBuildFuture);
                           }
                       }(),
                       _cancelState.getAbortOrStepdownToken())
                .thenRunOn(**executor)
                .then([this, factory, shardKeyIndexAdded](
                          const ReplIndexBuildState::IndexCatalogStats&) {
                    {
                        auto opCtx = _makeOperationContext(factory);
                        _verifyIndexesBuilt(opCtx.get(), shardKeyIndexAdded);
                    }
                    _transitionToApplying(factory);
                });
        });
}

ExecutorFuture<void> ReshardingRecipientService::RecipientStateMachine::
    _awaitAllDonorsBlockingWritesThenTransitionToStrictConsistency(
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    if (_recipientCtx.getState() > RecipientStateEnum::kApplying) {
        if (_recipientCtx.getState() == RecipientStateEnum::kStrictConsistency) {
            // The node stepped down after persisting kStrictConsistency but before the
            // resharding operation completed. The oplog entry may or may not have been
            // written before the stepdown. Check before writing to avoid a duplicate.
            if (!_hasAlreadyWrittenStrictConsistencyOplog(factory)) {
                _writeStrictConsistencyOplog(factory);
            } else {
                LOGV2(12340302,
                      "ReshardDoneCatchUpChangeEventO2Field oplog entry already exists, "
                      "skipping duplicate write on recovery",
                      logAttrs(_metadata.getSourceNss()),
                      "reshardingUUID"_attr = _metadata.getReshardingUUID());
            }
        }

        return ExecutorFuture<void>(**executor, Status::OK());
    }

    if (!_skipCloningAndApplying) {
        auto opCtx = _makeOperationContext(factory);
        _ensureDataReplicationStarted(opCtx.get(), executor, factory);
    }

    auto opCtx = _makeOperationContext(factory);
    return _updateCoordinator(opCtx.get(), executor, factory)
        .then([this] {
            if (_skipCloningAndApplying) {
                LOGV2(9110902,
                      "Skip fetching and applying oplog entries since this recipient shard is not "
                      "going to own any chunks for the collection after resharding");

                reshardingPauseRecipientBeforeWaitingForCriticalSection.pauseWhileSet();
                return future_util::withCancellation(_promises.getCoordinatorBlockingWritesFuture(),
                                                     _cancelState.getAbortOrStepdownToken());
            }

            {
                auto opCtx = cc().makeOperationContext();
                reshardingPauseRecipientDuringOplogApplication.pauseWhileSet(opCtx.get());
            }
            return future_util::withCancellation(_dataReplication->awaitStrictlyConsistent(),
                                                 _cancelState.getAbortOrStepdownToken());
        })
        .then([this, factory] {
            if (_skipCloningAndApplying) {
                return;
            }

            auto opCtx = _makeOperationContext(factory);
            _externalState->ensureReshardingStashCollectionsEmpty(
                opCtx.get(), _metadata.getSourceUUID(), _donorShards);
        })
        .then([this, factory] {
            if (!_isAlsoDonor) {
                auto opCtx = _makeOperationContext(factory);
                bool mustClearCollectionMetadata =
                    _metadata.getAuthoritativeMetadataAccessLevel() ==
                    ReshardingAuthoritativeMetadataAccessLevelEnum::kNone;
                ShardingRecoveryService::get(opCtx.get())
                    ->acquireRecoverableCriticalSectionBlockWrites(
                        opCtx.get(),
                        _metadata.getSourceNss(),
                        _critSecReason,
                        ShardingCatalogClient::writeConcernLocalHavingUpstreamWaiter(),
                        mustClearCollectionMetadata);
            }
            reshardingPauseRecipientBeforeEnteringStrictConsistency.pauseWhileSet();
            _transitionState(RecipientStateEnum::kStrictConsistency, factory);

            if (MONGO_unlikely(reshardingSkipWriteStrictConsistencyOplog.shouldFail())) {
                return;
            }

            _writeStrictConsistencyOplog(factory);
        });
}

bool ReshardingRecipientService::RecipientStateMachine::_hasAlreadyWrittenStrictConsistencyOplog(
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    // By the time we reach kStrictConsistency, the cloneTimestamp must have been set during the
    // kAwaitingFetchTimestamp -> kCreatingCollection transition.
    invariant(_cloneTimestamp);

    auto opCtx = _makeOperationContext(factory);
    DBDirectClient client(opCtx.get());
    FindCommandRequest findRequest{NamespaceString::kRsOplogNamespace};
    findRequest.setFilter(
        BSON("ts" << BSON("$gte" << *_cloneTimestamp) << "ns"
                  << NamespaceStringUtil::serialize(_metadata.getTempReshardingNss(),
                                                    SerializationContext::stateDefault())
                  << "o2.reshardDoneCatchUp" << BSON("$exists" << true)));
    findRequest.setSort(BSON("$natural" << -1));
    auto lastEntry = client.findOne(std::move(findRequest));
    return !lastEntry.isEmpty();
}

void ReshardingRecipientService::RecipientStateMachine::_writeStrictConsistencyOplog(
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    auto opCtx = _makeOperationContext(factory);
    notifyChangeStreamsOnReshardCollectionStrictConsistency(
        opCtx.get(), _metadata.getTempReshardingNss(), _metadata.getReshardingUUID());
    LOGV2(12340303,
          "Successfully wrote ReshardDoneCatchUp oplog entry",
          logAttrs(_metadata.getSourceNss()),
          "reshardingUUID"_attr = _metadata.getReshardingUUID());
}

void ReshardingRecipientService::RecipientStateMachine::_renameTemporaryReshardingCollection(
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    if (_recipientCtx.getState() == RecipientStateEnum::kDone) {
        return;
    }

    if (!_isAlsoDonor) {
        auto opCtx = _makeOperationContext(factory);
        // Allow bypassing user write blocking. The check has already been performed on the
        // db-primary shard's ReshardCollectionCoordinator.
        WriteBlockBypass::get(opCtx.get()).set(true);

        ShardingRecoveryService::get(opCtx.get())
            ->promoteRecoverableCriticalSectionToBlockAlsoReads(
                opCtx.get(),
                _metadata.getSourceNss(),
                _critSecReason,
                ShardingCatalogClient::writeConcernLocalHavingUpstreamWaiter());

        const bool mustClearCollectionMetadata = _metadata.getAuthoritativeMetadataAccessLevel() ==
            ReshardingAuthoritativeMetadataAccessLevelEnum::kNone;
        resharding::withCriticalSectionForTempCollection(
            opCtx.get(),
            _metadata.getTempReshardingNss(),
            _critSecReason,
            mustClearCollectionMetadata,
            [&] {
                resharding::data_copy::ensureTemporaryReshardingCollectionRenamed(opCtx.get(),
                                                                                  _metadata);

                if (_metadata.getAuthoritativeMetadataAccessLevel() >=
                    ReshardingAuthoritativeMetadataAccessLevelEnum::kWritesAllowed) {
                    shard_catalog_commit_for_resharding::commitRenameOfTemporaryCollection(
                        opCtx.get(),
                        _metadata.getTempReshardingNss(),
                        _metadata.getReshardingUUID(),
                        _metadata.getSourceNss(),
                        _metadata.getSourceUUID(),
                        _metadata.getPrimaryShardId() ==
                            ShardingState::get(opCtx.get())->shardId());
                }
            });
    }
}

void ReshardingRecipientService::RecipientStateMachine::_cleanupReshardingCollections(
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    reshardingPauseRecipientBeforeCleanup.pauseWhileSet();

    auto opCtx = _makeOperationContext(factory);

    resharding::data_copy::ensureOplogCollectionsDropped(
        opCtx.get(), _metadata.getReshardingUUID(), _metadata.getSourceUUID(), _donorShards);

    if (_cancelState.isAbortedOrSteppingDown() && !_cancelState.isSteppingDown()) {
        {
            // We need to do this even though the feature flag is not on because the resharding can
            // be aborted by setFCV downgrade, when the FCV is already in downgrading and the
            // feature flag is treated as off.
            auto* indexBuildsCoordinator = IndexBuildsCoordinator::get(opCtx.get());
            std::string abortReason(str::stream()
                                    << "Index builds on "
                                    << _metadata.getTempReshardingNss().toStringForErrorMsg()
                                    << " are aborted because resharding is aborted");
            indexBuildsCoordinator->abortCollectionIndexBuilds(opCtx.get(),
                                                               _metadata.getTempReshardingNss(),
                                                               _metadata.getReshardingUUID(),
                                                               abortReason);
            // abortCollectionIndexBuilds can return on index commit/abort without waiting the index
            // build done, so we need to explicitly wait here to make sure there is no building
            // index after this point.
            indexBuildsCoordinator->awaitNoIndexBuildInProgressForCollection(
                opCtx.get(), _metadata.getReshardingUUID());
        }
        const bool mustClearCollectionMetadata = _metadata.getAuthoritativeMetadataAccessLevel() ==
            ReshardingAuthoritativeMetadataAccessLevelEnum::kNone;
        resharding::withCriticalSectionForTempCollection(
            opCtx.get(),
            _metadata.getTempReshardingNss(),
            _critSecReason,
            mustClearCollectionMetadata,
            [&] {
                resharding::data_copy::ensureCollectionDropped(
                    opCtx.get(), _metadata.getTempReshardingNss(), _metadata.getReshardingUUID());

                if (_metadata.getAuthoritativeMetadataAccessLevel() >=
                    ReshardingAuthoritativeMetadataAccessLevelEnum::kWritesAllowed) {
                    shard_catalog_commit_for_resharding::commitDropCollection(
                        opCtx.get(),
                        _metadata.getTempReshardingNss(),
                        _metadata.getReshardingUUID());
                }
            });
    }

    resharding::data_copy::deleteRecipientResumeData(opCtx.get(), _metadata.getReshardingUUID());
}

void ReshardingRecipientService::RecipientStateMachine::_verifyCollectionOptions(
    OperationContext* opCtx) {
    if (!resharding::gReshardingCollectionOptionsVerification.load()) {
        return;
    }
    auto [sourceCollOptions, _] = _externalState->getCollectionOptions(
        opCtx,
        _metadata.getSourceNss(),
        _metadata.getSourceUUID(),
        *_cloneTimestamp,
        "loading collection options of source collection to verify collection options equality"sv);

    CollectionOptions sourceCollectionOptions = uassertStatusOK(
        CollectionOptions::parse(sourceCollOptions, CollectionOptions::parseForStorage));

    auto myShardId = _externalState->myShardId(opCtx->getServiceContext());

    auto [tempReshardingCollOptions, __] = _externalState->getCollectionOptions(
        opCtx,
        _metadata.getTempReshardingNss(),
        _metadata.getReshardingUUID(),
        boost::none,
        "loading collection options of the temporary resharding collection to verify collection options equality"sv,
        myShardId);

    CollectionOptions tempReshardingCollectionOptions = uassertStatusOK(
        CollectionOptions::parse(tempReshardingCollOptions, CollectionOptions::parseForStorage));

    uassert(
        9799200,
        str::stream() << "Resharded collection created non-matching collection options. "
                      << "Source collection options: " << sourceCollectionOptions.toBSON()
                      << " Resharded collection options: "
                      << tempReshardingCollectionOptions.toBSON(),
        tempReshardingCollectionOptions.matchesStorageOptions(
            sourceCollectionOptions, CollatorFactoryInterface::get(opCtx->getServiceContext())));
}

void ReshardingRecipientService::RecipientStateMachine::_verifyIndexesBuilt(
    OperationContext* opCtx, bool shardKeyIndexAdded) {
    if (!resharding::gReshardingIndexVerification.load()) {
        return;
    }

    // Any index build failure would have aborted resharding before reaching this point. These
    // checks guard against unexpected divergence in the resulting index specs.
    auto [normalizedSourceIdxSpecs, _] = _externalState->getCollectionIndexes(
        opCtx,
        _metadata.getSourceNss(),
        _metadata.getSourceUUID(),
        *_cloneTimestamp,
        "loading indexes to validate indexes on temporary resharding collection"sv,
        /*expandSimpleCollation=*/false);

    const auto& tempCollIdxSpecs = listIndexesEmptyListIfMissing(opCtx,
                                                                 _metadata.getTempReshardingNss(),
                                                                 ListIndexesInclude::kNothing,
                                                                 /*isRawDataRequest=*/true);

    // The listIndexes command always includes a 'collation' field in each index spec as of
    // SERVER-89953, even if it represents the simple collation. In contrast,
    // getCollectionIndexes() returns normalized specs where the 'collation' field is omitted
    // when it is a simple collation. Therefore, we normalize the listIndexes output here to
    // enable direct comparison between both formats.
    // TODO (SERVER-119573): Remove this normalization once listIndexes output matches storage
    // format.
    const auto& normalizedTempCollIdxSpecs =
        IndexCatalog::normalizeIndexSpecsFromListIndexes(tempCollIdxSpecs);

    // getCollectionIndexes() skips clustered indexes on the source since they are implicitly
    // re-created. Filter them from the temp specs as well so both sides are comparable.
    bool shardKeyIsClustered = false;
    std::vector<BSONObj> filteredTempCollIdxSpecs;
    for (const auto& spec : normalizedTempCollIdxSpecs) {
        if (!spec[IndexDescriptor::kClusteredFieldName]) {
            filteredTempCollIdxSpecs.push_back(spec);
        } else if (shardKeyIndexAdded) {
            shardKeyIsClustered =
                _metadata.getReshardingKey().toBSON().woCompare(spec["key"].Obj()) == 0;
        }
    }

    // shardKeyIsClustered indicates the clustered index covers the shard key, so no separate
    // index was built even though shardKeyIndexAdded=true.
    const auto expectedIndexCount =
        normalizedSourceIdxSpecs.size() + (shardKeyIndexAdded && !shardKeyIsClustered ? 1 : 0);

    if (filteredTempCollIdxSpecs.size() != expectedIndexCount) {
        auto indexNames = [](const std::vector<BSONObj>& specs) {
            BSONArrayBuilder arr;
            for (const auto& spec : specs)
                arr << spec.getStringField(IndexDescriptor::kIndexNameFieldName);
            return arr.arr().toString();
        };
        uasserted(
            12792800,
            str::stream() << "Resharded collection has unexpected number of indexes. Expected "
                          << expectedIndexCount << " but found " << filteredTempCollIdxSpecs.size()
                          << ". Temp collection indexes: " << indexNames(filteredTempCollIdxSpecs)
                          << ". Source indexes: " << indexNames(normalizedSourceIdxSpecs));
    }

    resharding::verifyIndexSpecsMatch(normalizedSourceIdxSpecs.cbegin(),
                                      normalizedSourceIdxSpecs.cend(),
                                      filteredTempCollIdxSpecs.cbegin(),
                                      filteredTempCollIdxSpecs.cend());
}

boost::optional<RecipientTransitionSnapshot>
ReshardingRecipientService::RecipientStateMachine::_readDurableSnapshot(
    OperationContext* opCtx, repl::ReadConcernLevel level) const {
    // DBDirectClient rejects a read concern on the find request and uses the one on the opCtx.
    ScopedReadConcern readConcern(opCtx, repl::ReadConcernArgs(level));
    boost::optional<RecipientTransitionSnapshot> durable;
    PersistentTaskStore<ReshardingRecipientDocument> store(
        NamespaceString::kRecipientReshardingOperationsNamespace);
    store.forEach(opCtx,
                  BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName
                       << _metadata.getReshardingUUID()),
                  [&](const ReshardingRecipientDocument& doc) {
                      durable = resharding::makeRecipientSnapshotFromDocument(doc);
                      return false;
                  });
    return durable;
}

void ReshardingRecipientService::RecipientStateMachine::_validatePreTransition(
    const RecipientTransitionSnapshot& before, const RecipientTransitionSnapshot& proposed) const {
    // _recipientCtx is only updated by the single state machine chain, so reading it here needs no
    // lock.
    const auto result = validateRecipientPreTransition(
        {.before = before, .proposed = proposed, .outgoingPhase = _recipientCtx.getState()});

    // A violation throws so the recipient moves to kError. Entering kError or kDone only fires the
    // tripwire, so the recipient can still record its failure or finish.
    if (resharding::ableToEnterErrorFlow(proposed.ctx.getState())) {
        tassert(result.status);
    } else {
        tassertNoThrow(result.status);
    }
}

void ReshardingRecipientService::RecipientStateMachine::_transitionState(
    RecipientStateEnum newState,
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    invariant(newState != RecipientStateEnum::kCreatingCollection &&
              newState != RecipientStateEnum::kError && newState != RecipientStateEnum::kDone);

    auto newRecipientCtx = _recipientCtx;
    newRecipientCtx.setState(newState);
    _transitionState(std::move(newRecipientCtx), boost::none, boost::none, factory);
}

void ReshardingRecipientService::RecipientStateMachine::_transitionState(
    RecipientShardContext&& newRecipientCtx,
    boost::optional<ReshardingRecipientService::RecipientStateMachine::CloneDetails>&& cloneDetails,
    boost::optional<mongo::Date_t> configStartTime,
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    invariant(newRecipientCtx.getState() != RecipientStateEnum::kAwaitingFetchTimestamp);

    // For logging purposes.
    auto oldState = _recipientCtx.getState();
    auto newState = newRecipientCtx.getState();

    reshardingRecipientFailInPhase.execute([&](const BSONObj& data) {
        auto targetPhase = idl::deserialize<RecipientStateEnum>(
            data.getStringField("phase"),
            IDLParserContext{"reshardingRecipientFailInPhase failpoint"});
        if (oldState != targetPhase) {
            return;
        }
        if (newState == RecipientStateEnum::kError || newState == RecipientStateEnum::kDone) {
            // The recipient does not expect to fail transitions to kError or kDone. Doing so will
            // lead to an fassert.
            return;
        }
        auto errorMessage = data.getStringField("errorMessage");
        uasserted(ErrorCodes::InternalError, errorMessage);
    });

    // The recipient state machine enters the kError state on unrecoverable errors and so we don't
    // expect it to ever transition from kError except to kDone.
    invariant(oldState != RecipientStateEnum::kError || newState == RecipientStateEnum::kDone);

    const bool validateTransition =
        resharding::isTransitionValidationEnabled(_forwardableOpMetadata);

    _updateRecipientDocument(std::move(newRecipientCtx),
                             std::move(cloneDetails),
                             std::move(configStartTime),
                             validateTransition,
                             factory);

    _metrics->onStateTransition(oldState, newState);

    LOGV2_INFO(5279506,
               "Transitioned resharding recipient state",
               "newState"_attr = idl::serialize(newState),
               "oldState"_attr = idl::serialize(oldState),
               logAttrs(_metadata.getSourceNss()),
               "collectionUUID"_attr = _metadata.getSourceUUID(),
               "reshardingUUID"_attr = _metadata.getReshardingUUID());

    // Wait for majority before fulfilling any promises, so that external callers waiting on a
    // specific event will not observe state that may be rolled back.
    auto opCtx = _makeOperationContext(factory);
    resharding::waitForMajority(opCtx.get(), _cancelState.getAbortOrStepdownToken())
        .get(opCtx.get());
    {
        std::lock_guard<std::mutex> lk(_mutex);
        _promises.onRecipientStateAdvanced(lk, newState);
        if (newState == RecipientStateEnum::kError) {
            _promises.setRecipientError(lk, resharding::getStatusFromAbortReason(_recipientCtx));
        }
    }
}

void ReshardingRecipientService::RecipientStateMachine::_transitionToCreatingCollection(
    ReshardingRecipientService::RecipientStateMachine::CloneDetails cloneDetails,
    const boost::optional<mongo::Date_t> startConfigTxnCloneTime,
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    auto newRecipientCtx = _recipientCtx;
    newRecipientCtx.setState(RecipientStateEnum::kCreatingCollection);
    _transitionState(
        std::move(newRecipientCtx), std::move(cloneDetails), startConfigTxnCloneTime, factory);
}

void ReshardingRecipientService::RecipientStateMachine::_transitionToApplying(
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    auto newRecipientCtx = _recipientCtx;
    newRecipientCtx.setState(RecipientStateEnum::kApplying);
    {
        auto opCtx = _makeOperationContext(factory);
        auto cloningMetrics = _tryFetchCloningMetrics(opCtx.get());
        if (cloningMetrics) {
            newRecipientCtx.setNumDocumentsCloned(cloningMetrics->getDocumentsCopied());
            newRecipientCtx.setTotalDocumentSize(cloningMetrics->getBytesCopied());
        }
    }
    _transitionState(std::move(newRecipientCtx), boost::none, boost::none, factory);
}

void ReshardingRecipientService::RecipientStateMachine::_transitionToError(
    Status abortReason, std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    auto newRecipientCtx = _recipientCtx;
    newRecipientCtx.setState(RecipientStateEnum::kError);
    resharding::emplaceTruncatedAbortReasonIfExists(newRecipientCtx, abortReason);
    _transitionState(std::move(newRecipientCtx), boost::none, boost::none, factory);
}

void ReshardingRecipientService::RecipientStateMachine::_transitionToDone(
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    auto newRecipientCtx = _recipientCtx;
    newRecipientCtx.setState(RecipientStateEnum::kDone);
    if (_cancelState.isAbortedOrSteppingDown() && !_cancelState.isSteppingDown()) {
        resharding::emplaceTruncatedAbortReasonIfExists(newRecipientCtx,
                                                        resharding::kCoordinatorAbortedError);
    }
    _transitionState(std::move(newRecipientCtx), boost::none, boost::none, factory);
}

/**
 * Returns a query filter of the form
 * {
 *     _id: <reshardingUUID>,
 *     recipientShards: {$elemMatch: {
 *         id: <this recipient's ShardId>,
 *         "mutableState.state: {$in: [ <list of valid current states> ]},
 *     }},
 * }
 */
BSONObj ReshardingRecipientService::RecipientStateMachine::_makeQueryForCoordinatorUpdate(
    const ShardId& shardId, RecipientStateEnum newState) {
    // The recipient only updates the coordinator when it transitions to states which the
    // coordinator depends on for its own transitions. The table maps the recipient states which
    // could be updated on the coordinator to the only states the recipient could have already
    // persisted to the current coordinator document in order for its transition to the newState to
    // be valid.
    static const stdx::unordered_map<RecipientStateEnum, std::vector<RecipientStateEnum>>
        validPreviousStateMap = {
            {RecipientStateEnum::kApplying, {RecipientStateEnum::kUnused}},
            {RecipientStateEnum::kStrictConsistency, {RecipientStateEnum::kApplying}},
            {RecipientStateEnum::kError,
             {RecipientStateEnum::kUnused, RecipientStateEnum::kApplying}},
            {RecipientStateEnum::kDone,
             {RecipientStateEnum::kUnused,
              RecipientStateEnum::kApplying,
              RecipientStateEnum::kStrictConsistency,
              RecipientStateEnum::kError}},
        };

    auto it = validPreviousStateMap.find(newState);
    invariant(it != validPreviousStateMap.end());

    // The network isn't perfectly reliable so it is possible for update commands sent by
    // _updateCoordinator() to be received out of order by the coordinator. To overcome this
    // behavior, the recipient shard includes the list of valid current states as part of
    // the update to transition to the next state. This way, the update from a delayed
    // message won't match the document if it or any later state transitions have already
    // occurred.
    BSONObjBuilder queryBuilder;
    {
        _metadata.getReshardingUUID().appendToBuilder(
            &queryBuilder, ReshardingCoordinatorDocument::kReshardingUUIDFieldName);

        BSONObjBuilder recipientShardsBuilder(
            queryBuilder.subobjStart(ReshardingCoordinatorDocument::kRecipientShardsFieldName));
        {
            BSONObjBuilder elemMatchBuilder(recipientShardsBuilder.subobjStart("$elemMatch"));
            {
                elemMatchBuilder.append(RecipientShardEntry::kIdFieldName, shardId);

                BSONObjBuilder mutableStateBuilder(elemMatchBuilder.subobjStart(
                    std::string{RecipientShardEntry::kMutableStateFieldName} + "." +
                    std::string{RecipientShardContext::kStateFieldName}));
                {
                    BSONArrayBuilder inBuilder(mutableStateBuilder.subarrayStart("$in"));
                    for (const auto& state : it->second) {
                        inBuilder.append(idl::serialize(state));
                    }
                }
            }
        }
    }

    return queryBuilder.obj();
}

ExecutorFuture<void> ReshardingRecipientService::RecipientStateMachine::_updateCoordinator(
    OperationContext* opCtx,
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    repl::ReplClientInfo::forClient(opCtx->getClient()).setLastOpToSystemLastOpTime(opCtx);
    auto clientOpTime = repl::ReplClientInfo::forClient(opCtx->getClient()).getLastOp();
    return WaitForMajorityService::get(opCtx->getServiceContext())
        .waitUntilMajorityForWrite(clientOpTime, CancellationToken::uncancelable())
        .thenRunOn(**executor)
        .then([this, factory] {
            auto opCtx = _makeOperationContext(factory);
            auto shardId = _externalState->myShardId(opCtx->getServiceContext());

            BSONObjBuilder updateBuilder;
            {
                BSONObjBuilder setBuilder(updateBuilder.subobjStart("$set"));
                {
                    setBuilder.append(
                        std::string{ReshardingCoordinatorDocument::kRecipientShardsFieldName} +
                            ".$." + std::string{RecipientShardEntry::kMutableStateFieldName},
                        _recipientCtx.toBSON());
                }
            }

            _externalState->updateCoordinatorDocument(
                opCtx.get(),
                _makeQueryForCoordinatorUpdate(shardId, _recipientCtx.getState()),
                updateBuilder.done());
        });
}

void ReshardingRecipientService::RecipientStateMachine::insertStateDocument(
    OperationContext* opCtx, const ReshardingRecipientDocument& recipientDoc) {
    PersistentTaskStore<ReshardingRecipientDocument> store(
        NamespaceString::kRecipientReshardingOperationsNamespace);
    store.add(opCtx, recipientDoc, kNoWaitWriteConcern);
}

void ReshardingRecipientService::RecipientStateMachine::commit() {
    std::lock_guard<std::mutex> lk(_mutex);
    tassert(ErrorCodes::ReshardCollectionInProgress,
            fmt::format(
                "Attempted to commit the resharding operation in an incorrect recipient state: {}",
                idl::serialize(_recipientCtx.getState())),
            _recipientCtx.getState() >= RecipientStateEnum::kStrictConsistency);

    _promises.fulfillCoordinatorCommit(lk);
}

void ReshardingRecipientService::RecipientStateMachine::_updateRecipientDocument(
    RecipientShardContext&& newRecipientCtx,
    boost::optional<ReshardingRecipientService::RecipientStateMachine::CloneDetails>&& cloneDetails,
    boost::optional<mongo::Date_t> configStartTime,
    bool validateTransition,
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    auto opCtx = _makeOperationContext(factory);
    PersistentTaskStore<ReshardingRecipientDocument> store(
        NamespaceString::kRecipientReshardingOperationsNamespace);
    Date_t timestamp = resharding::getCurrentTime();
    boost::optional<ChangeStreamsMonitorContext> newChangeStreamsCtx;
    if (_metadata.getPerformVerification() && !_skipCloningAndApplying &&
        newRecipientCtx.getState() == RecipientStateEnum::kApplying) {
        auto replClient = repl::ReplClientInfo::forClient(opCtx->getClient());
        replClient.setLastOpToSystemLastOpTime(opCtx.get());

        newChangeStreamsCtx = ChangeStreamsMonitorContext{replClient.getLastOp().getTimestamp() + 1,
                                                          0 /* DocumentsDelta */};
    }

    if (validateTransition) {
        // Read at local, because a majority read can miss our last write if the wait for majority
        // after it was interrupted, for example by an abort.
        const auto before =
            _readDurableSnapshot(opCtx.get(), repl::ReadConcernLevel::kLocalReadConcern);
        tassert(ErrorCodes::ReshardingPreconditionFailure,
                "Recipient document not found when validating its transition",
                before.has_value());

        _validatePreTransition(
            *before,
            resharding::makeProposedSnapshot(*before,
                                             {.ctx = newRecipientCtx,
                                              .cloneDetails = cloneDetails,
                                              .configStartTime = configStartTime,
                                              .changeStreamsMonitor = newChangeStreamsCtx}));
    }

    // Keep in sync with resharding::makeProposedSnapshot().
    BSONObjBuilder updateBuilder;
    {
        BSONObjBuilder setBuilder(updateBuilder.subobjStart("$set"));
        setBuilder.append(ReshardingRecipientDocument::kMutableStateFieldName,
                          newRecipientCtx.toBSON());

        if (cloneDetails) {
            setBuilder.append(ReshardingRecipientDocument::kCloneTimestampFieldName,
                              cloneDetails->cloneTimestamp);
            setBuilder.append(
                std::string{ReshardingRecipientDocument::kMetricsFieldName} + "." +
                    std::string{ReshardingRecipientMetrics::kApproxBytesToCopyFieldName},
                cloneDetails->approxBytesToCopy);
            setBuilder.append(
                std::string{ReshardingRecipientDocument::kMetricsFieldName} + "." +
                    std::string{ReshardingRecipientMetrics::kApproxDocumentsToCopyFieldName},
                cloneDetails->approxDocumentsToCopy);

            BSONArrayBuilder donorShardsArrayBuilder;
            for (const auto& donor : cloneDetails->donorShards) {
                donorShardsArrayBuilder.append(donor.toBSON());
            }

            setBuilder.append(ReshardingRecipientDocument::kDonorShardsFieldName,
                              donorShardsArrayBuilder.arr());
        }

        if (configStartTime) {
            setBuilder.append(ReshardingRecipientDocument::kStartConfigTxnCloneTimeFieldName,
                              *configStartTime);
        }

        if (newChangeStreamsCtx) {
            setBuilder.append(ReshardingRecipientDocument::kChangeStreamsMonitorFieldName,
                              newChangeStreamsCtx->toBSON());
        }

        buildStateDocumentMetricsForUpdate(setBuilder, newRecipientCtx, _metrics.get(), timestamp);

        setBuilder.doneFast();
    }

    store.update(opCtx.get(),
                 BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName
                      << _metadata.getReshardingUUID()),
                 updateBuilder.done(),
                 kNoWaitWriteConcern);

    {
        std::lock_guard<std::mutex> lk(_mutex);
        _recipientCtx = newRecipientCtx;
        if (newChangeStreamsCtx) {
            _changeStreamsMonitorCtx = *newChangeStreamsCtx;
        }
    }
    setMeticsAfterWrite(_metrics.get(), newRecipientCtx.getState(), timestamp);

    if (cloneDetails) {
        _cloneTimestamp = cloneDetails->cloneTimestamp;
        _donorShards = std::move(cloneDetails->donorShards);
    }

    if (configStartTime) {
        _startConfigTxnCloneAt = *configStartTime;
    }
}

void ReshardingRecipientService::RecipientStateMachine::_updateRecipientDocument(
    ChangeStreamsMonitorContext newChangeStreamsCtx,
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    invariant(_metadata.getPerformVerification());
    invariant(!_skipCloningAndApplying);

    auto opCtx = _makeOperationContext(factory);
    auto updateMod = BSON("$set" << BSON(ReshardingRecipientDocument::kChangeStreamsMonitorFieldName
                                         << newChangeStreamsCtx.toBSON()));
    PersistentTaskStore<ReshardingRecipientDocument> store(
        NamespaceString::kRecipientReshardingOperationsNamespace);
    store.update(opCtx.get(),
                 BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName
                      << _metadata.getReshardingUUID()),
                 updateMod,
                 kNoWaitWriteConcern);
    {
        std::lock_guard<std::mutex> lk(_mutex);
        _changeStreamsMonitorCtx = newChangeStreamsCtx;
    }
}

void ReshardingRecipientService::RecipientStateMachine::_removeRecipientDocument(
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    auto opCtx = _makeOperationContext(factory);

    const auto& nss = NamespaceString::kRecipientReshardingOperationsNamespace;
    writeConflictRetry(opCtx.get(), "RecipientStateMachine::_removeRecipientDocument", nss, [&] {
        const auto coll = acquireCollection(
            opCtx.get(),
            CollectionAcquisitionRequest(nss,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx.get()),
                                         AcquisitionPrerequisites::kWrite),
            MODE_IX);

        if (!coll.exists()) {
            return;
        }

        WriteUnitOfWork wuow(opCtx.get());

        shard_role_details::getRecoveryUnit(opCtx.get())
            ->onCommit([this](OperationContext*, boost::optional<Timestamp>) {
                std::lock_guard<std::mutex> lk(_mutex);
                ensureFulfilledPromise(lk, _completionPromise);
            });

        deleteObjects(opCtx.get(),
                      coll,
                      BSON(ReshardingRecipientDocument::kReshardingUUIDFieldName
                           << _metadata.getReshardingUUID()),
                      /*justOne=*/true);

        wuow.commit();
    });
}

ExecutorFuture<void> ReshardingRecipientService::RecipientStateMachine::_startMetrics(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    if (_metrics->mustRestoreExternallyTrackedRecipientFields(_recipientCtx.getState())) {
        return _restoreMetricsWithRetry(executor);
    }

    return ExecutorFuture<void>(**executor);
}

ExecutorFuture<void> ReshardingRecipientService::RecipientStateMachine::_restoreMetricsWithRetry(
    const std::shared_ptr<executor::ScopedTaskExecutor>& executor) {
    return _retryingCancelableOpCtxFactory
        ->withAutomaticRetry([this, executor](auto factory) { _restoreMetrics(factory); })
        .onTransientError([](const Status& status) {
            LOGV2(
                5992700, "Transient error while restoring metrics", "error"_attr = redact(status));
        })
        .onUnrecoverableError([](const Status& status) {
            LOGV2(10494608,
                  "Unrecoverable error while restoring metrics",
                  "error"_attr = redact(status));
        })
        .runOn(**executor, _cancelState.getAbortOrStepdownToken());
}

void ReshardingRecipientService::RecipientStateMachine::_restoreMetrics(
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory) {
    ReshardingMetrics::ExternallyTrackedRecipientFields externalMetrics;
    auto opCtx = _makeOperationContext(factory);
    [&] {
        const auto tempReshardingColl = acquireCollection(
            opCtx.get(),
            CollectionAcquisitionRequest::fromOpCtx(
                opCtx.get(), _metadata.getTempReshardingNss(), AcquisitionPrerequisites::kRead),
            MODE_IS);
        if (!tempReshardingColl.exists()) {
            return;
        }
        if (_recipientCtx.getState() != RecipientStateEnum::kCloning &&
            _recipientCtx.getState() != RecipientStateEnum::kBuildingIndex) {
            // Before cloning, these values are 0. After cloning these values are written to the
            // metrics section of the recipient state document and restored during metrics
            // initialization. This is so that applied oplog entries that add or remove
            // documents do not affect the cloning metrics.
            return;
        }
        auto& tempReshardingCollPtr = tempReshardingColl.getCollectionPtr();
        auto cloningMetrics = _tryFetchCloningMetrics(opCtx.get());
        externalMetrics.documentBytesCopied = cloningMetrics
            ? cloningMetrics->getBytesCopied()
            : tempReshardingCollPtr->dataSize(opCtx.get());
        externalMetrics.documentCountCopied = cloningMetrics
            ? cloningMetrics->getDocumentsCopied()
            : tempReshardingCollPtr->numRecords(opCtx.get());
    }();

    reshardingOpCtxKilledWhileRestoringMetrics.execute(
        [&opCtx](const BSONObj& data) { opCtx->markKilled(); });

    ShardApplierProgress shardApplierProgress;
    for (const auto& donor : _donorShards) {
        auto setOrAdd = [](auto& opt, auto add) {
            opt = opt.value_or(0) + add;
        };

        auto sourceIdBson =
            (ReshardingSourceId{_metadata.getReshardingUUID(), donor.getShardId()}).toBSON();

        if (_storeOplogFetcherProgress) {
            const auto fetcherProgressColl =
                acquireCollection(opCtx.get(),
                                  CollectionAcquisitionRequest(
                                      NamespaceString::kReshardingFetcherProgressNamespace,
                                      PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                      repl::ReadConcernArgs::get(opCtx.get()),
                                      AcquisitionPrerequisites::kRead),
                                  MODE_IS);
            if (fetcherProgressColl.exists()) {
                BSONObj result;
                Helpers::findOne(
                    opCtx.get(),
                    fetcherProgressColl,
                    BSON(ReshardingOplogFetcherProgress::kOplogSourceIdFieldName << sourceIdBson),
                    result);

                if (!result.isEmpty()) {
                    auto fetcherProgressDoc = ReshardingOplogFetcherProgress::parse(
                        result,
                        IDLParserContext("resharding-recipient-service-fetcher-progress-doc"));
                    setOrAdd(externalMetrics.oplogEntriesFetched,
                             fetcherProgressDoc.getNumEntriesFetched());
                }
            }
        } else {
            const auto oplogBufferColl =
                acquireCollection(opCtx.get(),
                                  CollectionAcquisitionRequest(
                                      resharding::getLocalOplogBufferNamespace(
                                          _metadata.getSourceUUID(), donor.getShardId()),
                                      PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                      repl::ReadConcernArgs::get(opCtx.get()),
                                      AcquisitionPrerequisites::kRead),
                                  MODE_IS);
            if (oplogBufferColl.exists()) {
                setOrAdd(externalMetrics.oplogEntriesFetched,
                         oplogBufferColl.getCollectionPtr()->numRecords(opCtx.get()));
            }
        }

        {
            const auto applierProgressColl =
                acquireCollection(opCtx.get(),
                                  CollectionAcquisitionRequest(
                                      NamespaceString::kReshardingApplierProgressNamespace,
                                      PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                      repl::ReadConcernArgs::get(opCtx.get()),
                                      AcquisitionPrerequisites::kRead),
                                  MODE_IS);

            if (applierProgressColl.exists()) {
                BSONObj result;
                Helpers::findOne(
                    opCtx.get(),
                    applierProgressColl,
                    BSON(ReshardingOplogApplierProgress::kOplogSourceIdFieldName << sourceIdBson),
                    result);

                if (!result.isEmpty()) {
                    auto [it, success] = shardApplierProgress.emplace(
                        donor.getShardId(),
                        ReshardingOplogApplierProgress::parse(
                            result,
                            IDLParserContext("resharding-recipient-service-applier-progress-doc")));
                    tassert(10795500, "Duplicate shardIds across donor shards", success);
                    setOrAdd(externalMetrics.oplogEntriesApplied,
                             it->second.getNumEntriesApplied());
                }
            }
        }
    }

    // Restore stats here where interrupts will never occur, this is to ensure we will update the
    // metrics only once.
    for (const auto& [_, progress] : shardApplierProgress) {
        externalMetrics.accumulateFrom(progress);
    }
    _initializeShardApplierMetrics(shardApplierProgress);

    _metrics->restoreExternallyTrackedRecipientFields(externalMetrics);
}

void ReshardingRecipientService::RecipientStateMachine::_initializeShardApplierMetrics(
    const boost::optional<ShardApplierProgress>& existingProgress) {
    if (!_applierMetricsMap.empty()) {
        invariant(_applierMetricsMap.size() == _donorShards.size(),
                  str::stream() << "applier metrics map size: " << _applierMetricsMap.size()
                                << " != donor shards count: " << _donorShards.size());
        return;
    }

    for (const auto& donor : _donorShards) {
        const auto& shardId = donor.getShardId();
        const auto& progress = [&]() -> boost::optional<ReshardingOplogApplierProgress> {
            if (!existingProgress) {
                return boost::none;
            }
            auto it = existingProgress->find(shardId);
            if (it == existingProgress->end()) {
                return boost::none;
            }
            return it->second;
        }();
        _applierMetricsMap.emplace(
            shardId,
            std::make_unique<ReshardingOplogApplierMetrics>(shardId, _metrics.get(), progress));
    }
}

void ReshardingRecipientService::RecipientStateMachine::_updateContextMetrics(
    OperationContext* opCtx) {
    const auto coll = acquireCollection(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(
            opCtx, _metadata.getTempReshardingNss(), AcquisitionPrerequisites::kRead),
        MODE_IS);

    if (coll.exists()) {
        if (_metadata.getPerformVerification()) {
            std::lock_guard<std::mutex> lk(_mutex);
            if (_changeStreamsMonitorCtx) {
                uassert(9858303,
                        "Recipient failed to record number of documents cloned "
                        "despite performVerification being enabled",
                        _recipientCtx.getNumDocumentsCloned() != boost::none);
            }
        }
        _recipientCtx.setTotalNumDocuments(coll.getCollectionPtr()->numRecords(opCtx));
        _recipientCtx.setTotalDocumentSize(coll.getCollectionPtr()->dataSize(opCtx));
    }

    auto optionalIndexCount = resharding::getIndexCount(opCtx, coll);
    if (optionalIndexCount) {
        _recipientCtx.setNumOfIndexes(*optionalIndexCount);
    }

    _metrics->updateRecipientCtx(_recipientCtx);
}

void ReshardingRecipientService::RecipientStateMachine::_tryFetchBuildIndexMetrics(
    OperationContext* opCtx) {
    try {
        auto tempReshardingColl = acquireCollectionMaybeLockFree(
            opCtx,
            CollectionAcquisitionRequest(
                _metadata.getTempReshardingNss(),
                // We just want to read the local catalog this resharding recipient is using
                // so we don't care about placement and read concern.
                PlacementConcern::kPretendUnsharded,
                repl::ReadConcernArgs::kLocal,
                AcquisitionPrerequisites::OperationType::kRead));
        uassert(ErrorCodes::NamespaceNotFound,
                fmt::format("{} not found", _metadata.getTempReshardingNss().toStringForErrorMsg()),
                tempReshardingColl.exists());

        const auto& indexCatalog = tempReshardingColl.getCollectionPtr()->getIndexCatalog();
        invariant(indexCatalog,
                  str::stream() << "Collection is missing index catalog: "
                                << _metadata.getTempReshardingNss().toStringForErrorMsg());
        _metrics->setIndexesToBuild(indexCatalog->numIndexesTotal());
        _metrics->setIndexesBuilt(indexCatalog->numIndexesReady());
    } catch (const DBException& e) {
        if (!opCtx->checkForInterruptNoAssert().isOK()) {
            // If the $currentOp operation itself was killed, don't bother logging the warning.
            return;
        }
        LOGV2_WARNING(
            9037600, "Unable to fetch index build metrics", "reason"_attr = redact(e.toStatus()));
    }
}

void ReshardingRecipientService::RecipientStateMachine::CloningMetrics::add(int64_t documentsCopied,
                                                                            int64_t bytesCopied) {
    _documentsCopied += documentsCopied;
    _bytesCopied += bytesCopied;
}

boost::optional<ReshardingRecipientService::RecipientStateMachine::CloningMetrics>
ReshardingRecipientService::RecipientStateMachine::_tryFetchCloningMetrics(
    OperationContext* opCtx) {
    // The cloning metrics are only available when verification is enabled and this recipient
    // did not skip cloning.
    if (!_metadata.getPerformVerification()) {
        return boost::none;
    }

    if (_skipCloningAndApplying || _skipCloning) {
        return CloningMetrics{};
    }

    CloningMetrics cloningMetrics;

    DBDirectClient client(opCtx);
    for (const auto& donor : _donorShards) {
        auto resumeDataId =
            (ReshardingRecipientResumeDataId{_metadata.getReshardingUUID(), donor.getShardId()})
                .toBSON();

        auto doc =
            client.findOne(NamespaceString::kRecipientReshardingResumeDataNamespace,
                           BSON(ReshardingRecipientResumeData::kIdFieldName << resumeDataId));

        if (doc.isEmpty()) {
            LOGV2_WARNING(
                9849001,
                "Could not find the collection cloner resume data document for a donor. This "
                "is expected when there are no documents for this recipient to copy from this "
                "donor",
                "donorShardId"_attr = donor.getShardId());
            continue;
        }

        auto parsedDoc =
            ReshardingRecipientResumeData::parse(doc, IDLParserContext("RecipientStateMachine"));
        uassert(
            9849002,
            str::stream() << "Expected the collection cloner resume data document for the donor "
                          << donor.getShardId() << " to have the number of documents cloned",
            parsedDoc.getDocumentsCopied());
        uassert(
            9849003,
            str::stream() << "Expected the collection cloner resume data document for the donor "
                          << donor.getShardId() << " to have the number of bytes cloned",
            parsedDoc.getBytesCopied());

        cloningMetrics.add(*parsedDoc.getDocumentsCopied(), *parsedDoc.getBytesCopied());
    }

    return cloningMetrics;
}

void ReshardingRecipientService::RecipientStateMachine::abort(bool isUserCancelled) {
    {
        std::lock_guard<std::mutex> lk(_mutex);
        _userCanceled.emplace(isUserCancelled);
        if (_dataReplication) {
            _dataReplication->shutdown();
        }
    }

    _cancelState.abort();

    reshardingPauseRecipientInAbortBeforePromiseSet.pauseWhileSet();

    {
        std::lock_guard<std::mutex> lk(_mutex);
        _promises.setCoordinatorError(lk, resharding::kCoordinatorAbortedError);
    }
}

void ReshardingRecipientService::RecipientStateMachine::_fulfillPromisesOnStepup(
    const ReshardingRecipientDocument& document) {
    std::lock_guard<std::mutex> lk(_mutex);
    _promises.recover(lk, document);
}

otel::traces::Span ReshardingRecipientService::RecipientStateMachine::_startSpan(
    std::shared_ptr<otel::TelemetryContext> telemetryCtx, otel::traces::SpanName spanName) {
    auto span = otel::traces::Span::start(telemetryCtx, spanName);
    TRACING_SPAN_ATTR(span, "reshardingUUID", _metadata.getReshardingUUID().toString());
    return span;
}

namespace resharding {

RecipientTransitionSnapshot makeRecipientSnapshotFromDocument(
    const ReshardingRecipientDocument& doc) {
    RecipientTransitionSnapshot snapshot;
    snapshot.ctx = doc.getMutableState();
    snapshot.cloneTimestamp = doc.getCloneTimestamp();
    if (const auto& metrics = doc.getMetrics()) {
        snapshot.approxDocumentsToCopy = metrics->getApproxDocumentsToCopy();
        snapshot.approxBytesToCopy = metrics->getApproxBytesToCopy();
    }
    snapshot.startConfigTxnCloneTime = doc.getStartConfigTxnCloneTime();
    snapshot.changeStreamsMonitor = doc.getChangeStreamsMonitor();
    // The options, including the donors' minFetchTimestamps, are chained into the document.
    snapshot.options = doc.getReshardingRecipientOptions();
    snapshot.performVerification = doc.getPerformVerification();
    return snapshot;
}

// Mirrors the $set built by _updateRecipientDocument() for a new recipient context, and must change
// with it. The metrics timestamps and final copied counts are not modelled.
RecipientTransitionSnapshot makeProposedSnapshot(const RecipientTransitionSnapshot& before,
                                                 RecipientProposedChanges changes) {
    auto proposed = before;
    proposed.ctx = std::move(changes.ctx);
    if (auto& details = changes.cloneDetails) {
        proposed.cloneTimestamp = details->cloneTimestamp;
        proposed.approxDocumentsToCopy = details->approxDocumentsToCopy;
        proposed.approxBytesToCopy = details->approxBytesToCopy;
        proposed.options.setDonorShards(std::move(details->donorShards));
    }
    if (changes.configStartTime) {
        proposed.startConfigTxnCloneTime = changes.configStartTime;
    }
    if (changes.changeStreamsMonitor) {
        proposed.changeStreamsMonitor = std::move(changes.changeStreamsMonitor);
    }
    return proposed;
}

}  // namespace resharding

}  // namespace mongo
