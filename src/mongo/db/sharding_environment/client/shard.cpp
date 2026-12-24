// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/sharding_environment/client/shard.h"

#include "mongo/client/connection_string.h"
#include "mongo/client/remote_command_retry_scheduler.h"
#include "mongo/client/retry_strategy.h"
#include "mongo/client/retry_strategy_server_parameters_gen.h"
#include "mongo/db/error_labels.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/service_context.h"
#include "mongo/db/sharding_environment/shard_shared_state_cache.h"
#include "mongo/executor/remote_command_response.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/atomic.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <limits>

#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kSharding


namespace mongo {
namespace {

Shard::RetryPolicy getPolicyForStartTransaction(
    Shard::RetryPolicy retryPolicy,
    Shard::RetryStrategy::RequestStartTransactionState isStartTransaction) {
    // If startTransaction is true, it is not safe to retry unless the response includes a
    // retryable error label, so we demote the policy (unless it is already kNoRetry). If the error
    // was due to an unclean shutdown, the transaction may not be reaped on participant shards,
    // which can cause the retry to fail due to readConcern conflicts with the stale metadata on the
    // participants.
    if (retryPolicy != Shard::RetryPolicy::kNoRetry &&
        isStartTransaction ==
            Shard::RetryStrategy::RequestStartTransactionState::kStartingTransaction) {
        return Shard::RetryPolicy::kStrictlyNotIdempotent;
    } else {
        return retryPolicy;
    }
}

auto makeRetryCriteriaForShard(
    const Shard& shard,
    Shard::RetryPolicy retryPolicy,
    Shard::RetryStrategy::RequestStartTransactionState isStartTransaction)
    -> AdaptiveRetryStrategy::RetryCriteria {
    Shard::RetryPolicy validatedRetryPolicy =
        getPolicyForStartTransaction(retryPolicy, isStartTransaction);
    return
        [validatedRetryPolicy, shard = &shard](Status s, std::span<const std::string> errorLabels) {
            return shard->isRetriableError(s, errorLabels, validatedRetryPolicy);
        };
}

auto makeRetryCriteriaForConnectionType(
    ConnectionString::ConnectionType connectionType,
    Shard::RetryPolicy retryPolicy,
    Shard::RetryStrategy::RequestStartTransactionState isStartTransaction)
    -> AdaptiveRetryStrategy::RetryCriteria {
    tassert(10944501,
            str::stream() << "Unexpected ConnectionString type "
                          << ConnectionString::typeToString(connectionType),
            connectionType == ConnectionString::ConnectionType::kLocal ||
                connectionType == ConnectionString::ConnectionType::kReplicaSet);

    Shard::RetryPolicy validatedRetryPolicy =
        getPolicyForStartTransaction(retryPolicy, isStartTransaction);

    switch (connectionType) {
        case ConnectionString::ConnectionType::kLocal:
            return [validatedRetryPolicy](Status s, std::span<const std::string> errorLabels) {
                return Shard::localIsRetriableError(s, errorLabels, validatedRetryPolicy);
            };
        case ConnectionString::ConnectionType::kReplicaSet:
            return [validatedRetryPolicy](Status s, std::span<const std::string> errorLabels) {
                return Shard::remoteIsRetriableError(s, errorLabels, validatedRetryPolicy);
            };
        default:
            MONGO_UNREACHABLE;
    }
}

auto backoffFromMaxRetryAttempts(std::int32_t maxRetryAttempts) {
    const auto parameters = DefaultRetryStrategy::getRetryParametersFromServerParameters();
    return DefaultRetryStrategy::RetryParameters{
        .maxRetryAttempts = maxRetryAttempts,
        .baseBackoff = parameters.baseBackoff,
        .maxBackoff = parameters.maxBackoff,
    };
}

struct RunCommandResult {
    StatusWith<Shard::CommandResponse> swResponse;

    // The effective status represents the combined status of three possible failure sources:
    // - A local error,
    // - An error code in the command response,
    // - A write concern error code.
    Status effectiveStatus;
};

template <std::invocable<const TargetingMetadata&> F>
requires(std::same_as<std::invoke_result_t<F, const TargetingMetadata&>, RunCommandResult>)
StatusWith<Shard::CommandResponse> runCommandWithRetryStrategy(Interruptible* interruptible,
                                                               RetryStrategy& strategy,
                                                               F runOperation) {
    boost::optional<RunCommandResult> lastResult;

    auto effectiveStatus = runWithRetryStrategy(
        interruptible, strategy, [&](const TargetingMetadata& targetingMetadata) {
            lastResult.reset();

            auto [swResponse, status] = runOperation(targetingMetadata);

            lastResult.emplace(swResponse, status);

            if (!status.isOK()) {
                return RetryStrategy::Result<Shard::CommandResponse>{
                    status,
                    Shard::CommandResponse::getErrorLabels(swResponse),
                    swResponse.isOK() ? swResponse.getValue().hostAndPort : boost::none,
                    Shard::CommandResponse::getBaseBackoffMS(swResponse)};
            }

            const auto& response = swResponse.getValue();
            return RetryStrategy::Result{response, response.hostAndPort};
        });

    bool exceptionThrownDuringRetry = !lastResult || effectiveStatus != lastResult->effectiveStatus;
    return exceptionThrownDuringRetry ? effectiveStatus : StatusWith{lastResult->swResponse};
}

}  // namespace

Shard::RetryStrategy::RetryStrategy(
    const Shard& shard,
    Shard::RetryPolicy retryPolicy,
    Shard::RetryStrategy::RequestStartTransactionState isStartTransaction)
    : RetryStrategy{makeRetryCriteriaForShard(shard, retryPolicy, isStartTransaction),
                    DefaultRetryStrategy::getRetryParametersFromServerParameters(),
                    *shard._sharedState} {}

Shard::RetryStrategy::RetryStrategy(
    const Shard& shard,
    Shard::RetryPolicy retryPolicy,
    std::int32_t maxRetryAttempts,
    Shard::RetryStrategy::RequestStartTransactionState isStartTransaction)
    : RetryStrategy{makeRetryCriteriaForShard(shard, retryPolicy, isStartTransaction),
                    backoffFromMaxRetryAttempts(maxRetryAttempts),
                    *shard._sharedState} {}

Shard::RetryStrategy::RetryStrategy(
    ConnectionString::ConnectionType connectionType,
    ShardSharedStateCache::State& state,
    Shard::RetryPolicy retryPolicy,
    Shard::RetryStrategy::RequestStartTransactionState isStartTransaction)
    : RetryStrategy{
          makeRetryCriteriaForConnectionType(connectionType, retryPolicy, isStartTransaction),
          DefaultRetryStrategy::getRetryParametersFromServerParameters(),
          state} {}


Shard::RetryStrategy::RetryStrategy(AdaptiveRetryStrategy::RetryCriteria retryCriteria,
                                    AdaptiveRetryStrategy::RetryParameters parameters,
                                    ShardSharedStateCache::State& sharedState)
    : _underlyingStrategy{sharedState.retryBudget, std::move(retryCriteria), parameters},
      _stats{&sharedState.stats} {}

bool Shard::RetryStrategy::recordFailureAndEvaluateShouldRetry(
    Status s,
    const boost::optional<HostAndPort>& target,
    std::span<const std::string> errorLabels,
    boost::optional<Milliseconds> baseBackoffMS) {
    const bool willRetry = _underlyingStrategy.recordFailureAndEvaluateShouldRetry(
        s, target, errorLabels, baseBackoffMS);

    _recordOperationAttempted();

    if (containsSystemOverloadedErrorLabel(errorLabels)) {
        _stats->numOverloadErrorsReceived.addAndFetch(1);
        _precedingErrorWasOverload = true;
    } else {
        _precedingErrorWasOverload = false;
    }

    return willRetry;
}

void Shard::RetryStrategy::recordSuccess(const boost::optional<HostAndPort>& target) {
    _underlyingStrategy.recordSuccess(target);

    _recordOperationAttempted();

    if (_retriedAtLeastOnceDueToOverload) {
        _stats->numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.addAndFetch(1);
    }
}

void Shard::RetryStrategy::recordBackoff(Milliseconds backoff) {
    _underlyingStrategy.recordBackoff(backoff);
    _stats->totalBackoffTimeMillis.addAndFetch(backoff.count());
}

void Shard::RetryStrategy::_recordOperationAttempted() {
    if (!_recordedAttempted) {
        _recordedAttempted = true;
        _stats->numOperationsAttempted.addAndFetch(1);
    } else if (_precedingErrorWasOverload) {
        _stats->numRetriesDueToOverloadAttempted.addAndFetch(1);

        // Prevent double counting of "at least once" metric.
        if (!_retriedAtLeastOnceDueToOverload) {
            _stats->numOperationsRetriedAtLeastOnceDueToOverload.addAndFetch(1);
            _retriedAtLeastOnceDueToOverload = true;
        }
    }

    if (getTargetingMetadata().stats) {
        auto previousRetargetCounter = std::exchange(
            _numRetargets, getTargetingMetadata().stats->numTargetingAvoidedDeprioritized.load());
        if (previousRetargetCounter < _numRetargets) {
            _stats->numRetriesRetargetedDueToOverload.addAndFetch(_numRetargets -
                                                                  previousRetargetCounter);
        }
    }
}

Status Shard::CommandResponse::getEffectiveStatus(
    const StatusWith<Shard::CommandResponse>& swResponse) {
    // Check if the request even reached the shard.
    if (!swResponse.isOK()) {
        return swResponse.getStatus();
    }

    auto& response = swResponse.getValue();

    // If the request reached the shard, check if the command failed.
    if (!response.commandStatus.isOK()) {
        return response.commandStatus;
    }

    // Finally check if the write concern failed.
    if (!response.writeConcernStatus.isOK()) {
        return response.writeConcernStatus;
    }

    return Status::OK();
}

std::vector<std::string> Shard::CommandResponse::getErrorLabels(
    const StatusWith<Shard::CommandResponse>& swResponse) {
    // Check if the request even reached the shard.
    if (!swResponse.isOK()) {
        return {};
    }

    auto& response = swResponse.getValue();

    if (response.commandStatus.isOK()) {
        return {};
    }

    if (BSONElement errorLabelsElement = response.response[kErrorLabelsFieldName];
        !errorLabelsElement.eoo()) {
        auto errorLabelsArray = errorLabelsElement.Array();

        std::vector<std::string> errorLabels{};
        errorLabels.resize(errorLabelsArray.size());

        std::ranges::transform(errorLabelsArray, errorLabels.begin(), [](const BSONElement& data) {
            return data.String();
        });

        return errorLabels;
    }

    return {};
}

boost::optional<Milliseconds> Shard::CommandResponse::getBaseBackoffMS(
    const StatusWith<Shard::CommandResponse>& swResponse) {
    // Check if the request even reached the shard.
    if (!swResponse.isOK()) {
        return boost::none;
    }

    auto& response = swResponse.getValue();

    if (response.commandStatus.isOK()) {
        return boost::none;
    }

    return executor::extractBaseBackoffMS(response.response);
}

Status Shard::CommandResponse::processBatchWriteResponse(
    StatusWith<Shard::CommandResponse> swResponse, BatchedCommandResponse* batchResponse) {
    auto status = getEffectiveStatus(swResponse);
    if (status.isOK()) {
        std::string errmsg;
        if (!batchResponse->parseBSON(swResponse.getValue().response, &errmsg)) {
            status = Status(ErrorCodes::FailedToParse,
                            str::stream() << "Failed to parse write response: " << errmsg);
        } else {
            status = batchResponse->toStatus();
        }
    }

    if (!status.isOK()) {
        batchResponse->clear();
        batchResponse->setStatus(status);
    }

    return status;
}

bool Shard::shouldErrorBePropagated(ErrorCodes::Error code) {
    return !isMongosRetriableError(code) && (code != ErrorCodes::NetworkInterfaceExceededTimeLimit);
}

Shard::Shard(const ShardId& id, std::shared_ptr<ShardSharedStateCache::State> sharedState)
    : _id(id), _sharedState{std::move(sharedState)} {}

std::shared_ptr<ShardSharedStateCache::State> Shard::getSharedState() const {
    return _sharedState;
}

AdaptiveRetryStrategy::RetryBudget& Shard::getRetryBudget_forTest() const {
    return _sharedState->retryBudget;
}

bool Shard::isConfig() const {
    return _id == ShardId::kConfigServerId;
}

bool Shard::localIsRetriableError(const Status& status,
                                  std::span<const std::string> errorLabels,
                                  RetryPolicy options) {
    const auto code = status.code();
    switch (options) {
        case RetryPolicy::kNoRetry: {
            return false;
        } break;

        case RetryPolicy::kIdempotent: {
            return code == ErrorCodes::WriteConcernTimeout ||
                DefaultRetryStrategy::defaultRetryCriteria(status, errorLabels);
        } break;

        case RetryPolicy::kIdempotentOrCursorInvalidated: {
            return localIsRetriableError(status, errorLabels, Shard::RetryPolicy::kIdempotent) ||
                ErrorCodes::isCursorInvalidatedError(code);
        } break;

        case RetryPolicy::kNotIdempotent: {
            return DefaultRetryStrategy::unconditionallyRetryableCriteria(status, errorLabels);
        } break;

        case RetryPolicy::kStrictlyNotIdempotent: {
            return DefaultRetryStrategy::unconditionallyRetryableCriteria(status, errorLabels);
        } break;
    }

    MONGO_UNREACHABLE;
}

bool Shard::remoteIsRetriableError(const Status& status,
                                   std::span<const std::string> errorLabels,
                                   RetryPolicy options) {
    if (gInternalProhibitShardOperationRetry.loadRelaxed()) {
        return false;
    }

    const auto code = status.code();

    switch (options) {
        case RetryPolicy::kNoRetry: {
            return false;
        } break;

        case RetryPolicy::kIdempotent: {
            return isMongosRetriableError(code) ||
                DefaultRetryStrategy::defaultRetryCriteria(status, errorLabels);
        } break;

        case RetryPolicy::kIdempotentOrCursorInvalidated: {
            return remoteIsRetriableError(status, errorLabels, Shard::RetryPolicy::kIdempotent) ||
                ErrorCodes::isCursorInvalidatedError(code);
        } break;

        case RetryPolicy::kNotIdempotent: {
            return ErrorCodes::isNotPrimaryError(code) ||
                DefaultRetryStrategy::unconditionallyRetryableCriteria(status, errorLabels);
        } break;

        case RetryPolicy::kStrictlyNotIdempotent: {
            return DefaultRetryStrategy::unconditionallyRetryableCriteria(status, errorLabels);
        } break;
    }

    MONGO_UNREACHABLE;
}

StatusWith<Shard::CommandResponse> Shard::runCommandWithIndefiniteRetries(
    OperationContext* opCtx,
    const ReadPreferenceSetting& readPref,
    const DatabaseName& dbName,
    const BSONObj& cmdObj,
    RetryPolicy retryPolicy) {
    return runCommandWithIndefiniteRetries(
        opCtx, readPref, dbName, cmdObj, Milliseconds::max(), retryPolicy);
}

StatusWith<Shard::CommandResponse> Shard::runCommandWithIndefiniteRetries(
    OperationContext* opCtx,
    const ReadPreferenceSetting& readPref,
    const DatabaseName& dbName,
    const BSONObj& cmdObj,
    Milliseconds maxTimeMSOverride,
    RetryPolicy retryPolicy) {
    return _runCommandImpl(opCtx,
                           readPref,
                           dbName,
                           cmdObj,
                           maxTimeMSOverride,
                           retryPolicy,
                           std::numeric_limits<std::int32_t>::max());
}

StatusWith<Shard::CommandResponse> Shard::runCommand(OperationContext* opCtx,
                                                     const ReadPreferenceSetting& readPref,
                                                     const DatabaseName& dbName,
                                                     const BSONObj& cmdObj,
                                                     RetryPolicy retryPolicy) {
    return runCommand(opCtx, readPref, dbName, cmdObj, Milliseconds::max(), retryPolicy);
}

StatusWith<Shard::CommandResponse> Shard::runCommand(OperationContext* opCtx,
                                                     const ReadPreferenceSetting& readPref,
                                                     const DatabaseName& dbName,
                                                     const BSONObj& cmdObj,
                                                     Milliseconds maxTimeMSOverride,
                                                     RetryPolicy retryPolicy,
                                                     TimeoutPolicy timeoutPolicy) {
    return _runCommandImpl(opCtx,
                           readPref,
                           dbName,
                           cmdObj,
                           maxTimeMSOverride,
                           retryPolicy,
                           gDefaultClientMaxRetryAttempts.load(),
                           timeoutPolicy);
}

StatusWith<Shard::CommandResponse> Shard::_runCommandImpl(OperationContext* opCtx,
                                                          const ReadPreferenceSetting& readPref,
                                                          const DatabaseName& dbName,
                                                          const BSONObj& cmdObj,
                                                          Milliseconds maxTimeMSOverride,
                                                          RetryPolicy retryPolicy,
                                                          std::int32_t maxRetryAttempt,
                                                          TimeoutPolicy timeoutPolicy) {
    Shard::RetryStrategy::RequestStartTransactionState isStartTransaction =
        Shard::RetryStrategy::extractRequestTransactionState(cmdObj);
    auto retryStrategy = RetryStrategyWithFailureRetryHook{
        RetryStrategy{*this, retryPolicy, maxRetryAttempt, isStartTransaction}, [&](Status status) {
            LOGV2(22720,
                  "Command failed with a retryable error and will be retried",
                  "command"_attr = redact(cmdObj),
                  "error"_attr = redact(status));
        }};
    return runCommandWithRetryStrategy(
        opCtx, retryStrategy, [&](const TargetingMetadata& targetingMetadata) {
            auto swResponse = _runCommand(opCtx,
                                          readPref,
                                          targetingMetadata,
                                          dbName,
                                          maxTimeMSOverride,
                                          cmdObj,
                                          timeoutPolicy);
            auto effectiveStatus = CommandResponse::getEffectiveStatus(swResponse);
            return RunCommandResult{swResponse, effectiveStatus};
        });
}

StatusWith<Shard::QueryResponse> Shard::runExhaustiveCursorCommand(
    OperationContext* opCtx,
    const ReadPreferenceSetting& readPref,
    const DatabaseName& dbName,
    const BSONObj& cmdObj,
    Milliseconds maxTimeMSOverride) {
    Shard::RetryStrategy::RequestStartTransactionState isStartTransaction =
        Shard::RetryStrategy::extractRequestTransactionState(cmdObj);
    RetryStrategy retryStrategy{*this, RetryPolicy::kIdempotent, isStartTransaction};

    return runWithRetryStrategy(
        opCtx, retryStrategy, [&](const TargetingMetadata& targetingMetadata) {
            return _runExhaustiveCursorCommand(
                opCtx, readPref, targetingMetadata, dbName, maxTimeMSOverride, cmdObj);
        });
}

StatusWith<Shard::QueryResponse> Shard::exhaustiveFindOnConfig(
    OperationContext* opCtx,
    const ReadPreferenceSetting& readPref,
    const repl::ReadConcernArgs& readConcern,
    const NamespaceString& nss,
    const BSONObj& query,
    const BSONObj& sort,
    const boost::optional<long long> limit,
    const boost::optional<BSONObj>& hint,
    const boost::optional<BSONObj>& projection) {
    // Do not allow exhaustive finds to be run against regular shards.
    invariant(isConfig());
    Shard::RetryStrategy::RequestStartTransactionState isStartTransaction =
        Shard::RetryStrategy::extractRequestTransactionState(query);
    RetryStrategy retryStrategy{*this, RetryPolicy::kIdempotent, isStartTransaction};
    return runWithRetryStrategy(
        opCtx, retryStrategy, [&](const TargetingMetadata& targetingMetadata) {
            return _exhaustiveFindOnConfig(opCtx,
                                           readPref,
                                           targetingMetadata,
                                           readConcern,
                                           nss,
                                           query,
                                           sort,
                                           limit,
                                           hint,
                                           projection);
        });
}

Status Shard::runAggregation(
    OperationContext* opCtx,
    const AggregateCommandRequest& aggRequest,
    RetryPolicy retryPolicy,
    std::function<bool(const std::vector<BSONObj>& batch,
                       const boost::optional<BSONObj>& postBatchResumeToken)> onBatch,
    std::function<void(const Status&)> onRetry) {
    return runAggregation(
        opCtx,
        aggRequest,
        retryPolicy,
        [onBatch = std::move(onBatch)](const std::vector<BSONObj>& batch,
                                       const AggregationBatchInfo& info) {
            return onBatch(batch, info.postBatchResumeToken);
        },
        std::move(onRetry));
}

Status Shard::runAggregation(OperationContext* opCtx,
                             const AggregateCommandRequest& aggRequest,
                             RetryPolicy retryPolicy,
                             AggregationBatchCallback onBatch,
                             std::function<void(const Status&)> onRetry) {
    Shard::RetryStrategy::RequestStartTransactionState isStartTransaction =
        Shard::RetryStrategy::extractRequestTransactionState(aggRequest.getGenericArguments());
    RetryStrategyWithFailureRetryHook retryStrategy{
        RetryStrategy{*this, retryPolicy, isStartTransaction}, onRetry};

    auto status =
        runWithRetryStrategy(opCtx, retryStrategy, [&](const TargetingMetadata& targetingMetadata) {
            return _runAggregation(opCtx, targetingMetadata, aggRequest, onBatch);
        });

    return status.getStatus();
}

BatchedCommandResponse Shard::_submitBatchWriteCommand(OperationContext* opCtx,
                                                       const BSONObj& serialisedBatchRequest,
                                                       const DatabaseName& dbName,
                                                       Milliseconds maxTimeMS,
                                                       RetryPolicy retryPolicy) {
    Shard::RetryStrategy::RequestStartTransactionState isStartTransaction =
        Shard::RetryStrategy::extractRequestTransactionState(serialisedBatchRequest);
    auto retryStrategy = RetryStrategyWithFailureRetryHook{
        RetryStrategy{*this, retryPolicy, isStartTransaction}, [&](Status status) {
            LOGV2_DEBUG(22721,
                        2,
                        "Batch write command failed with retryable error and will be retried",
                        "shardId"_attr = getId(),
                        "error"_attr = redact(status));
        }};
    BatchedCommandResponse batchResponse;
    Status lastWriteStatus = Status::OK();

    auto status =
        runCommandWithRetryStrategy(
            opCtx,
            retryStrategy,
            [&](const TargetingMetadata& targetingMetadata) {
                auto swResponse = _runCommand(opCtx,
                                              ReadPreferenceSetting{ReadPreference::PrimaryOnly},
                                              targetingMetadata,
                                              dbName,
                                              maxTimeMS,
                                              serialisedBatchRequest);
                auto writeStatus =
                    CommandResponse::processBatchWriteResponse(swResponse, &batchResponse);
                lastWriteStatus = writeStatus;
                return RunCommandResult{
                    .swResponse = swResponse,
                    .effectiveStatus = writeStatus,
                };
            })
            .getStatus();

    // The last status will be different than the status of runCommandWithRetryStrategy if the
    // operation was interrupted.
    if (lastWriteStatus != status) {
        uassertStatusOK(status);
    }

    return batchResponse;
}

Milliseconds Shard::getConfiguredTimeoutForOperationOnNamespace(const NamespaceString& nss) {
    if (nss == NamespaceString::kConfigsvrChunksNamespace) {
        return Milliseconds(gFindChunksOnConfigTimeoutMS.load());
    }
    if (nss == NamespaceString::kConfigsvrShardsNamespace) {
        return Milliseconds(gFindShardsOnConfigTimeoutMS.load());
    }

    return Milliseconds(defaultConfigCommandTimeoutMS.load());
}


StatusWith<std::vector<BSONObj>> Shard::runAggregationWithResult(
    OperationContext* opCtx,
    const AggregateCommandRequest& aggRequest,
    Shard::RetryPolicy retryPolicy) {
    std::vector<BSONObj> aggResult;
    auto callback = [&aggResult](const std::vector<BSONObj>& batch, const AggregationBatchInfo&) {
        aggResult.insert(aggResult.end(),
                         std::make_move_iterator(batch.begin()),
                         std::make_move_iterator(batch.end()));
        return true;
    };
    Shard::RetryStrategy::RequestStartTransactionState isStartTransaction =
        Shard::RetryStrategy::extractRequestTransactionState(aggRequest.getGenericArguments());
    RetryStrategyWithFailureRetryHook retryStrategy{
        RetryStrategy{*this, retryPolicy, isStartTransaction}, [&](Status s) {
            aggResult.clear();
        }};

    auto status =
        runWithRetryStrategy(opCtx, retryStrategy, [&](const TargetingMetadata& targetingMetadata) {
            return _runAggregation(opCtx, targetingMetadata, aggRequest, callback);
        });

    if (status.isOK()) {
        return aggResult;
    }

    return status.getStatus();
}

}  // namespace mongo
