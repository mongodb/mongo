// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/db/query/compiler/ce/persistence/psame_task.h"
#include "mongo/util/modules.h"

namespace mongo {

class OperationContext;

/** Executes a task synchronously using the worker's interruptible operation context. */
class [[MONGO_MOD_PUBLIC]] PSAMETaskExecutor {
public:
    virtual ~PSAMETaskExecutor() = default;

    // The worker retains ownership of the task for the duration of this call. Implementations must
    // observe opCtx interruption and may report failures by returning a non-OK status or throwing.
    virtual Status run(OperationContext* opCtx, const PSAMETask& task) = 0;
};

}  // namespace mongo
