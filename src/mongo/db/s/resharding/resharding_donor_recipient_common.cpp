// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/s/resharding/resharding_donor_recipient_common.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/db/client.h"
#include "mongo/db/persistent_task_store.h"
#include "mongo/db/s/resharding/resharding_donor_service.h"
#include "mongo/db/s/resharding/resharding_recipient_service.h"
#include "mongo/db/s/resharding/resharding_util.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/collection_sharding_runtime.h"
#include "mongo/db/shard_role/shard_catalog/shard_filtering_metadata_refresh.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/db/storage/duplicate_key_error_info.h"
#include "mongo/db/topology/user_write_block/replica_set_write_block_state.h"
#include "mongo/db/versioning_protocol/chunk_version.h"
#include "mongo/executor/task_executor_pool.h"
#include "mongo/logv2/log.h"
#include "mongo/s/resharding/common_types_gen.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/cancellation.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/future.h"
#include "mongo/util/future_impl.h"
#include "mongo/util/future_util.h"
#include "mongo/util/time_support.h"

#include <initializer_list>
#include <string>
#include <type_traits>
#include <utility>

#include <absl/container/node_hash_set.h>
#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kResharding

namespace mongo {
namespace resharding {

using DonorStateMachine = ReshardingDonorService::DonorStateMachine;
using RecipientStateMachine = ReshardingRecipientService::RecipientStateMachine;

namespace {
MONGO_FAIL_POINT_DEFINE(reshardingInterruptAfterInsertStateMachineDocument);

const Backoff kExponentialBackoff(Seconds(1), Milliseconds::max());

template <class StateMachine, class ReshardingDocument>
void ensureStateDocumentInserted(OperationContext* opCtx, const ReshardingDocument& doc) {
    try {
        StateMachine::insertStateDocument(opCtx, doc);
    } catch (const ExceptionFor<ErrorCodes::DuplicateKey>& ex) {
        // It's possible that the state document was already previously inserted in the following
        // cases:
        // 1. The document was inserted previously, but the opCtx was interrupted before the
        // state machine was started in-memory with getOrCreate(), e.g. due to a chunk migration
        // (see SERVER-74647)
        // 2. It is theoretically possible for a series of stepdowns and step-ups to lead a
        // scenario where a stale but now re-elected primary attempts to insert the state document
        // when another node which was primary had already done so. Rather than attempt to prevent
        // replica set member state transitions while the participant initialization command runs,
        // we instead swallow the DuplicateKey exception. This is safe because
        // PrimaryOnlyService::onStepUp() will have constructed a new instance of the resharding
        // state machine.
        auto dupeKeyInfo = ex.extraInfo<DuplicateKeyErrorInfo>();
        invariant(dupeKeyInfo->getDuplicatedKeyValue().binaryEqual(
            BSON("_id" << doc.getReshardingUUID())));
    }
}

}  // namespace

template <class Service, class StateMachine, class ReshardingDocument>
void createReshardingStateMachine(OperationContext* opCtx, const ReshardingDocument& doc) {
    if constexpr (std::is_same_v<Service, ReshardingRecipientService>) {
        if (!doc.getSkipCloningAndApplying().value_or(false)) {
            uassertStatusOK(
                ReplicaSetWriteBlockState::get(opCtx)->checkIfIncomingReshardingAllowedToStart(
                    opCtx));
        }
    }

    // Inserting the resharding state document must happen synchronously with the participant
    // initialization command for the w:majority wait from the resharding coordinator to mean that
    // this replica set shard cannot forget about being a participant.
    ensureStateDocumentInserted<StateMachine>(opCtx, doc);

    reshardingInterruptAfterInsertStateMachineDocument.execute([&opCtx](const BSONObj& data) {
        // If an 'errorCode' is provided, instead throw that error directly.
        if (auto errorCodeElem = data["errorCode"]) {
            uasserted(ErrorCodes::Error(errorCodeElem.safeNumberInt()),
                      "Failing createReshardingStateMachine due to failpoint");
        }
        opCtx->markKilled();
    });

    auto registry = repl::PrimaryOnlyServiceRegistry::get(opCtx->getServiceContext());
    auto service = registry->lookupServiceByName(Service::kServiceName);
    StateMachine::getOrCreate(opCtx, service, doc.toBSON());
}

template void
createReshardingStateMachine<ReshardingDonorService, DonorStateMachine, ReshardingDonorDocument>(
    OperationContext*, const ReshardingDonorDocument&);
template void createReshardingStateMachine<ReshardingRecipientService,
                                           RecipientStateMachine,
                                           ReshardingRecipientDocument>(
    OperationContext*, const ReshardingRecipientDocument&);

void waitForStateDocumentMajorityCommitted(OperationContext* opCtx) {
    waitForMajority(opCtx, opCtx->getCancellationToken()).get(opCtx);
}

void clearCollectionMetadata(OperationContext* opCtx, bool scheduleAsyncRefresh) {
    stdx::unordered_set<NamespaceString> namespacesToRefresh;
    for (const NamespaceString& homeToReshardingDocs :
         {NamespaceString::kDonorReshardingOperationsNamespace,
          NamespaceString::kRecipientReshardingOperationsNamespace}) {
        PersistentTaskStore<CommonReshardingMetadata> store(homeToReshardingDocs);

        store.forEach(opCtx, BSONObj{}, [&](CommonReshardingMetadata reshardingDoc) -> bool {
            namespacesToRefresh.insert(reshardingDoc.getSourceNss());
            namespacesToRefresh.insert(reshardingDoc.getTempReshardingNss());

            return true;
        });
    }
    clearCollectionMetadata(opCtx, namespacesToRefresh, scheduleAsyncRefresh);
}

void clearCollectionMetadata(OperationContext* opCtx,
                             stdx::unordered_set<NamespaceString> namespacesToRefresh,
                             bool scheduleAsyncRefresh) {
    auto* catalogCache = Grid::get(opCtx)->catalogCache();

    for (const auto& nss : namespacesToRefresh) {
        if (nss.isTemporaryReshardingCollection()) {
            // We clear the routing information for the temporary resharding namespace to ensure all
            // new donor shard primaries will refresh from the config server and see the chunk
            // distribution for the ongoing resharding operation.
            catalogCache->invalidateCollectionEntry_LINEARIZABLE(nss);
        }

        {
            auto scopedCsr = CollectionShardingRuntime::acquireExclusive(opCtx, nss);
            scopedCsr->clearCollectionMetadata(opCtx);
        }

        if (!scheduleAsyncRefresh) {
            continue;
        }

        AsyncTry([svcCtx = opCtx->getServiceContext(), nss] {
            ThreadClient tc("TriggerReshardingRecovery", svcCtx->getService());
            auto opCtx = tc->makeOperationContext();
            uassertStatusOK(FilteringMetadataCache::get(opCtx.get())
                                ->onShardVersionMismatch(
                                    opCtx.get(), nss, /*chunkVersionReceived=*/boost::none));
        })
            .until([](const Status& status) {
                if (!status.isOK()) {
                    LOGV2_WARNING(5498101,
                                  "Error on deferred shardVersion recovery execution",
                                  "error"_attr = redact(status));
                }
                return status.isOK();
            })
            .withBackoffBetweenIterations(kExponentialBackoff)
            .on(Grid::get(opCtx)->getExecutorPool()->getFixedExecutor(),
                CancellationToken::uncancelable())
            .getAsync([](auto) {});
    }
}

bool isRetryableChangeStreamsMonitorError(const Status& status) {
    return status.isA<ErrorCategory::RetriableError>() ||
        status == ErrorCodes::FailedToSatisfyReadPreference ||
        status.isA<ErrorCategory::CursorInvalidatedError>() || status == ErrorCodes::Interrupted ||
        status.isA<ErrorCategory::ExceededTimeLimitError>() ||
        status.isA<ErrorCategory::NetworkTimeoutError>() ||
        status == ErrorCodes::ShardingStateNotInitialized;
}

}  // namespace resharding

}  // namespace mongo
