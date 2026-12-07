// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/memory_tracking/shared_budget_scope.h"

#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/memory_tracking/shared_memory_budget.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/logv2/log.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {

SharedBudgetScope::SharedBudgetScope(std::shared_ptr<OperationMemoryUsageTracker> mainTracker,
                                     std::shared_ptr<SharedMemoryBudget> budget,
                                     OperationMemoryUsageTracker* workerTracker)
    : _mainTracker(std::move(mainTracker)),
      _budget(std::move(budget)),
      _workerTracker(workerTracker) {}

std::unique_ptr<SharedBudgetScope> SharedBudgetScope::create(OperationContext* mainOpCtx,
                                                             OperationContext* workerOpCtx) {
    if (!feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled()) {
        return nullptr;
    }

    auto mainTracker = OperationMemoryUsageTracker::getOrCreateOwning(mainOpCtx);
    auto budget = mainTracker->getOrCreateSharedBudget(mainOpCtx);

    // Before any job runs on the worker, so its stages find a connected tracker.
    auto workerTracker = OperationMemoryUsageTracker::getOrCreateOwning(workerOpCtx);
    workerTracker->connectToSharedBudget(workerOpCtx, budget);

    // Counted only once the worker is connected, so the release balances it.
    budget->addLease();
    return std::unique_ptr<SharedBudgetScope>(
        new SharedBudgetScope(std::move(mainTracker), std::move(budget), workerTracker.get()));
}

SharedBudgetScope::~SharedBudgetScope() {
    // What the worker has not synced yet goes to the budget, and the worker stops feeding it.
    _workerTracker->disconnectWorker();

    const int32_t remaining = _budget->releaseLease();
    if (remaining < 0) {
        LOGV2_ERROR(13556109,
                    "Released a shared memory budget lease that was never taken",
                    "remaining"_attr = remaining);
        return;
    }

    // The last lease: the operation is back on one thread.
    if (remaining == 0) {
        _mainTracker->tryDisconnectFromSharedBudget();
    }
}

}  // namespace mongo
