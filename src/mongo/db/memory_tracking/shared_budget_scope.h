// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/util/modules.h"

#include <memory>

namespace mongo {

class OperationContext;
class OperationMemoryUsageTracker;
class SharedMemoryBudget;

/**
 * Counts a worker thread's memory with the rest of the operation, for as long as the scope lives.
 * The worker has its own OperationContext, so without it the worker's memory would go uncounted.
 *
 * Creating it connects the worker's tracker to the operation's SharedMemoryBudget, creating the
 * budget if needed. Destroying it releases the worker's lease; the last release disconnects the
 * main tracker, taking the operation back to one thread.
 *
 * Must be destroyed before the worker's OperationContext. The last release writes to the main
 * tracker, so destroy it on the thread running the operation or, between getMores, the thread that
 * has the cursor pinned or is destroying it.
 */
class [[MONGO_MOD_PUBLIC]] SharedBudgetScope {
public:
    SharedBudgetScope(const SharedBudgetScope&) = delete;
    SharedBudgetScope& operator=(const SharedBudgetScope&) = delete;

    /**
     * Call on the thread that runs the operation, before any job runs on the worker. Returns
     * nullptr if memory tracking is disabled.
     */
    static std::unique_ptr<SharedBudgetScope> create(OperationContext* mainOpCtx,
                                                     OperationContext* workerOpCtx);

    /**
     * Flushes the worker's figures, ends its lease and, if it was the last, disconnects the main
     * tracker. Never throws.
     */
    ~SharedBudgetScope();

private:
    SharedBudgetScope(std::shared_ptr<OperationMemoryUsageTracker> mainTracker,
                      std::shared_ptr<SharedMemoryBudget> budget,
                      OperationMemoryUsageTracker* workerTracker);

    // Kept alive until the last lease ends; the main opCtx can be replaced between getMores.
    std::shared_ptr<OperationMemoryUsageTracker> _mainTracker;
    std::shared_ptr<SharedMemoryBudget> _budget;

    // Owned by the worker's OperationContext, which outlives this scope.
    OperationMemoryUsageTracker* _workerTracker;
};

}  // namespace mongo
