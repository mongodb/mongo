// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/persistence/psame_task_executor.h"

#include "mongo/db/operation_context.h"
#include "mongo/db/query/compiler/ce/persistence/refresh_collection_stats_task.h"
#include "mongo/db/query/compiler/ce/sampling/fetch_and_persist_sample_task.h"
#include "mongo/db/query/compiler/ce/sampling/sample_manager.h"
#include "mongo/util/assert_util.h"

#include <utility>

namespace mongo {

std::unique_ptr<PSAMETaskExecutor> PSAMETaskExecutor::make(PSAMEQueue& queue) {
    // TODO SERVER-140996: Determine the yield policy needed for consistent background sampling.
    return std::make_unique<PSAMETaskExecutor>(std::make_unique<ce::SampleManager>(
        PlanYieldPolicy::YieldPolicy::YIELD_AUTO, nullptr, queue));
}

PSAMETaskExecutor::PSAMETaskExecutor(
    std::unique_ptr<ce::SamplePersistentStatsManager> sampleManager)
    : _sampleManager(std::move(sampleManager)) {
    tassert(13542106, "PSAMETaskExecutor requires a sample manager", _sampleManager);
}

Status PSAMETaskExecutor::run(OperationContext* opCtx, std::unique_ptr<PSAMETask> task) {
    tassert(13542107, "PSAMETaskExecutor requires a task", task);

    if (const auto* fetchAndPersistSample =
            dynamic_cast<const ce::FetchAndPersistSampleTask*>(task.get())) {
        return _sampleManager->refresh(opCtx, fetchAndPersistSample->spec()).getStatus();
    }

    if (const auto* refreshCollectionStatsTask =
            dynamic_cast<const RefreshCollectionStatsTask*>(task.get())) {
        return _sampleManager->refreshAllStatsForColl(opCtx,
                                                      refreshCollectionStatsTask->nssOrUUID());
    }

    tasserted(13542105, "PSAMETaskExecutor cannot run a task of an unknown type");
}

}  // namespace mongo
