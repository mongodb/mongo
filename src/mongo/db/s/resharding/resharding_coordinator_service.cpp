// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/s/resharding/resharding_coordinator_service.h"

#include "mongo/db/commands/feature_compatibility_version.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/s/resharding/resharding_coordinator.h"
#include "mongo/db/s/resharding/resharding_coordinator_service_external_state.h"
#include "mongo/db/s/resharding/resharding_startup_server_parameters_gen.h"
#include "mongo/db/s/resharding/resharding_util.h"
#include "mongo/s/resharding/resharding_coordinator_service_conflicting_op_in_progress_info.h"
#include "mongo/s/resharding/resharding_feature_flag_gen.h"
#include "mongo/util/fail_point.h"

#include <algorithm>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kResharding

namespace mongo {

MONGO_FAIL_POINT_DEFINE(reshardCollectionJoinedExistingOperation);

namespace {

const Backoff kExponentialBackoff(Seconds(1), Milliseconds::max());

bool shouldStopAttemptingToCreateIndex(Status status, const CancellationToken& token) {
    return status.isOK() || token.isCanceled();
}

}  // namespace

auto ReshardingCoordinatorService::getThreadPoolLimits() const -> ThreadPoolLimits {
    return {.maxThreads =
                static_cast<size_t>(resharding::gReshardingCoordinatorServiceMaxThreadCount)};
}

std::unique_ptr<repl::PrimaryOnlyServiceExecutionResource>
ReshardingCoordinatorService::makeExecutionResource() const {
    return std::make_unique<repl::PerInstanceExecutionResource>(
        static_cast<size_t>(resharding::gReshardingCoordinatorServiceMaxThreadCount));
}

namespace {

bool hasAlreadyCompleted(const ReshardingCoordinator& instance) {
    // An instance recovered from a kQuiesced document has also already completed, even though its
    // freshly started chain of work has not fulfilled its completion promise yet.
    return instance.isRecoveryInQuiesce() || instance.getCompletionFuture().isReady();
}

bool allowsConcurrentResharding(const ReshardingCoordinatorDocument& coordinatorDoc) {
    return resharding::isEnabledWithPinnedVersion(coordinatorDoc.getForwardableOpMetadata(),
                                                  resharding::gFeatureFlagConcurrentResharding);
}

using Coordinators = std::vector<std::shared_ptr<const ReshardingCoordinator>>;

Coordinators toCoordinators(
    const std::vector<const repl::PrimaryOnlyService::Instance*>& instances) {
    Coordinators coordinators;
    for (const auto& instance : instances) {
        coordinators.push_back(checked_pointer_cast<const ReshardingCoordinator>(
            checked_cast<const ReshardingCoordinator*>(instance)->shared_from_this()));
    }
    return coordinators;
}

// Whether 'instance' runs the operation that 'coordinatorDoc' describes. Resharding commands with
// no user resharding UUID match an instance with the same namespace and shard key that was also
// started with none, while a user resharding UUID matches only the original instance.
bool isJoinCandidate(const ReshardingCoordinator& instance,
                     const ReshardingCoordinatorDocument& coordinatorDoc) {
    const auto& metadata = instance.getMetadata();
    const bool isUserReshardingUUIDSame =
        metadata.getUserReshardingUUID() == coordinatorDoc.getUserReshardingUUID();
    const bool isNssSame = metadata.getSourceNss() == coordinatorDoc.getSourceNss();
    const bool isReshardingKeySame = SimpleBSONObjComparator::kInstance.evaluate(
        metadata.getReshardingKey().toBSON() == coordinatorDoc.getReshardingKey().toBSON());
    const bool isProvenanceSame =
        metadata.getProvenance() == coordinatorDoc.getCommonReshardingMetadata().getProvenance();
    return isUserReshardingUUIDSame && isNssSame && isReshardingKeySame && isProvenanceSame;
}

// Returns the existing instance that runs the same operation as 'coordinatorDoc', or nullptr if
// there is none. Whether it is compatible with the request is up to the caller.
std::shared_ptr<const ReshardingCoordinator> findJoinCandidate(
    const ReshardingCoordinatorDocument& coordinatorDoc, const Coordinators& existingInstances) {
    for (const auto& instance : existingInstances) {
        if (isJoinCandidate(*instance, coordinatorDoc)) {
            return instance;
        }
    }
    return nullptr;
}

// Throws ConflictingOperationInProgress if an existing instance prevents 'coordinatorDoc' from
// starting a new operation without being the same operation.
void checkNoConflictingInstances(const ReshardingCoordinatorDocument& coordinatorDoc,
                                 const Coordinators& existingInstances) {
    const bool allowConcurrentResharding = allowsConcurrentResharding(coordinatorDoc);

    for (const auto& instance : existingInstances) {
        if (allowConcurrentResharding &&
            instance->getMetadata().getSourceNss() != coordinatorDoc.getSourceNss()) {
            continue;
        }

        if (isJoinCandidate(*instance, coordinatorDoc)) {
            continue;
        }

        // Instances which have already completed do not conflict with other instances, unless
        // their user resharding UUIDs are the same.
        const bool isUserReshardingUUIDSame = instance->getMetadata().getUserReshardingUUID() ==
            coordinatorDoc.getUserReshardingUUID();
        if (!isUserReshardingUUIDSame && hasAlreadyCompleted(*instance)) {
            LOGV2_DEBUG(7760400,
                        1,
                        "Ignoring 'conflict' with completed instance of resharding",
                        "newNss"_attr = coordinatorDoc.getSourceNss(),
                        "oldNss"_attr = instance->getMetadata().getSourceNss(),
                        "newUUID"_attr = coordinatorDoc.getReshardingUUID(),
                        "oldUUID"_attr = instance->getMetadata().getReshardingUUID());
            continue;
        }

        const std::string conflictMsg = allowConcurrentResharding
            ? str::stream() << "Another resharding operation with different arguments is already "
                               "active for the same namespace, resharding failed to start for "
                            << coordinatorDoc.getSourceNss().toStringForErrorMsg()
                            << ". Concurrent resharding operations are only allowed on distinct "
                               "namespaces"
            : str::stream() << "Only one resharding operation is allowed to be active at a "
                               "time, resharding failed to start for "
                            << coordinatorDoc.getSourceNss().toStringForErrorMsg();
        iasserted(ErrorCodes::ConflictingOperationInProgress, conflictMsg);
    }
}

size_t countActiveInstancesOnOtherNamespaces(const NamespaceString& nss,
                                             const Coordinators& existingInstances) {
    return std::ranges::count_if(existingInstances, [&](const auto& instance) {
        return instance->getMetadata().getSourceNss() != nss && !hasAlreadyCompleted(*instance);
    });
}

// Throws if a new instance for the operation described by 'coordinatorDoc' cannot be started right
// now. For example, because we've reached the concurrency limit or there is an ongoing FCV
// transition.
void checkAbleToStartNewInstance(OperationContext* opCtx,
                                 const ReshardingCoordinatorDocument& coordinatorDoc,
                                 const Coordinators& existingInstances) {
    if (allowsConcurrentResharding(coordinatorDoc)) {
        // Each resharding coordinator blocks at least 2 threads on delta collectors.
        const size_t maxConcurrentReshardings = resharding::getMaxConcurrentReshardings();
        iassert(ErrorCodes::ConflictingOperationInProgress,
                str::stream() << "Maximum number of concurrent resharding operations ("
                              << maxConcurrentReshardings
                              << ") reached, which is derived from the resharding coordinator "
                                 "service thread pool size, resharding failed to start for "
                              << coordinatorDoc.getSourceNss().toStringForErrorMsg(),
                countActiveInstancesOnOtherNamespaces(
                    coordinatorDoc.getSourceNss(), existingInstances) < maxConcurrentReshardings);
    }

    // Refuse to create a new resharding coordinator while an FCV upgrade/downgrade is in progress.
    // Otherwise a resharding operation could start after existing reshardings have been drained as
    // part of the FCV transition and then complete across the FCV change, potentially leaving the
    // metadata in an inconsistent state.
    //
    // TODO(SERVER-131381): Review/rework this logic to avoid relying on FCV internals via the
    // isFcvTransitionInProgress() function.
    uassert(ErrorCodes::CommandNotSupported,
            "Resharding is not supported during FCV changes, please wait for the FCV change to "
            "complete.",
            !isFcvTransitionInProgress(opCtx));
}

}  // namespace

std::shared_ptr<const ReshardingCoordinator> ReshardingCoordinatorService::getOrCreateCoordinator(
    OperationContext* opCtx,
    const ReshardingCoordinatorDocument& coordinatorDoc,
    const FixedFCVRegion& fcvRegion) {
    try {
        return std::shared_ptr<const ReshardingCoordinator>(
            ReshardingCoordinator::getOrCreate(opCtx, this, coordinatorDoc.toBSON(), fcvRegion));
    } catch (
        const ExceptionFor<ErrorCodes::ReshardingCoordinatorServiceConflictingOperationInProgress>&
            ex) {
        reshardCollectionJoinedExistingOperation.pauseWhileSet(opCtx);
        return checked_pointer_cast<const ReshardingCoordinator>(
            ex.extraInfo<ReshardingCoordinatorServiceConflictingOperationInProgressInfo>()
                ->getInstance());
    } catch (const ExceptionFor<ErrorCodes::ConflictingOperationInProgress>& ex) {
        uasserted(ErrorCodes::ReshardCollectionInProgress, ex.toStatus().reason());
    }
}

void ReshardingCoordinatorService::checkIfConflictsWithOtherInstances(
    OperationContext* opCtx,
    BSONObj initialState,
    const std::vector<const PrimaryOnlyService::Instance*>& existingInstances) {
    auto coordinatorDoc = ReshardingCoordinatorDocument::parse(
        initialState,
        IDLParserContext("ReshardingCoordinatorService::checkIfConflictsWithOtherInstances"));

    const auto coordinators = toCoordinators(existingInstances);

    if (auto joinCandidate = findJoinCandidate(coordinatorDoc, coordinators)) {
        std::string userReshardingIdMsg;
        if (coordinatorDoc.getUserReshardingUUID()) {
            userReshardingIdMsg = str::stream()
                << " and user resharding UUID " << coordinatorDoc.getUserReshardingUUID();
        }

        iasserted(ReshardingCoordinatorServiceConflictingOperationInProgressInfo(joinCandidate),
                  str::stream() << "Found an active resharding operation for "
                                << coordinatorDoc.getSourceNss().toStringForErrorMsg()
                                << " with resharding key "
                                << coordinatorDoc.getReshardingKey().toString()
                                << userReshardingIdMsg);
    }

    checkNoConflictingInstances(coordinatorDoc, coordinators);

    checkAbleToStartNewInstance(opCtx, coordinatorDoc, coordinators);
}

std::shared_ptr<repl::PrimaryOnlyService::Instance> ReshardingCoordinatorService::constructInstance(
    BSONObj initialState) {
    return std::make_shared<ReshardingCoordinator>(
        this,
        ReshardingCoordinatorDocument::parse(initialState,
                                             IDLParserContext("ReshardingCoordinatorStateDoc")),
        std::make_shared<ReshardingCoordinatorExternalStateImpl>(),
        _serviceContext);
}

std::shared_ptr<ReshardingCoordinator> ReshardingCoordinator::getOrCreate(
    OperationContext* opCtx,
    repl::PrimaryOnlyService* service,
    BSONObj initialState,
    const FixedFCVRegion&,
    bool checkOptions) {
    return TypedInstance::getOrCreate(opCtx, service, std::move(initialState), checkOptions);
}

ExecutorFuture<void> ReshardingCoordinatorService::_rebuildService(
    std::shared_ptr<executor::ScopedTaskExecutor> executor, const CancellationToken& token) {

    return AsyncTry([this] {
               auto nss = getStateDocumentsNS();

               AllowOpCtxWhenServiceRebuildingBlock allowOpCtxBlock(Client::getCurrent());
               auto opCtxHolder = cc().makeOperationContext();
               auto opCtx = opCtxHolder.get();
               DBDirectClient client(opCtx);
               BSONObj result;
               client.runCommand(nss.dbName(), BSON("create" << nss.coll()), result);
               const auto& status = getStatusFromCommandResult(result);
               if (status.code() != ErrorCodes::NamespaceExists) {
                   uassertStatusOK(status);
               }
           })
        .until([token](Status status) { return shouldStopAttemptingToCreateIndex(status, token); })
        .withBackoffBetweenIterations(kExponentialBackoff)
        .on(**executor, CancellationToken::uncancelable());
}

void ReshardingCoordinatorService::abortAllReshardCollection(
    OperationContext* opCtx, ReshardingCoordinator::AbortRequest abortRequest) {
    std::vector<SharedSemiFuture<void>> reshardingCoordinatorFutures;

    for (auto& instance : getAllInstances(opCtx)) {
        auto reshardingCoordinator = checked_pointer_cast<ReshardingCoordinator>(instance);
        reshardingCoordinatorFutures.push_back(
            reshardingCoordinator->getQuiescePeriodFinishedFuture());
        reshardingCoordinator->abort(abortRequest);
    }

    for (auto&& future : reshardingCoordinatorFutures) {
        future.wait(opCtx);
    }
}

void ReshardingCoordinatorService::stepDown_forTest() {
    LOGV2(12755408, "Performing resharding coordinator service stepdown for test");
    onStepDown_forTest();
}

void ReshardingCoordinatorService::stepUp_forTest() {
    LOGV2(12755409, "Performing resharding coordinator service stepup for test");
    onStepUp_forTest();
}

}  // namespace mongo
