// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/memory_tracking/memory_usage_tracker.h"
#include "mongo/db/operation_context.h"

#include <cstdint>

namespace mongo::ce {

/**
 * Charges 'bytes' of sampling memory to the operation's memory tracker for as long as the returned
 * token lives, and checks that the operation remains below the memory limit. The token must not
 * outlive the operation.
 */
[[nodiscard]] SimpleMemoryUsageToken chargeSampleMemory(OperationContext* opCtx, int64_t bytes);

/**
 * Charges 'bytes' of sampling memory to 'token' and checks that the operation remains below the
 * memory limit.
 */
void chargeSampleMemory(OperationContext* opCtx, SimpleMemoryUsageToken& token, int64_t bytes);

}  // namespace mongo::ce
