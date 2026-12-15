// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/compiler/ce/persistence/psame_queue.h"
#include "mongo/db/query/compiler/ce/persistence/psame_task.h"
#include "mongo/db/query/compiler/ce/sampling/sample_manager.h"
#include "mongo/util/modules.h"

#include <memory>

namespace mongo {

/**
 * Runs PSAME tasks.
 */
class [[MONGO_MOD_PUBLIC]] PSAMETaskExecutor {
public:
    // Creates the production executor. 'queue' must outlive the executor.
    static std::unique_ptr<PSAMETaskExecutor> make(PSAMEQueue& queue);

    /**
     * 'sampleManager' runs the tasks about samples, for as long as this executor lives.
     */
    explicit PSAMETaskExecutor(std::unique_ptr<ce::SamplePersistentStatsManager> sampleManager);

    virtual ~PSAMETaskExecutor() = default;

    /**
     * Runs 'task' synchronously.
     */
    virtual Status run(OperationContext* opCtx, std::unique_ptr<PSAMETask> task);

protected:
    PSAMETaskExecutor() = default;

private:
    const std::unique_ptr<ce::SamplePersistentStatsManager> _sampleManager;
};

}  // namespace mongo
