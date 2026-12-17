// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/timestamp.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/rss/persistence_provider.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/util/modules.h"

namespace [[MONGO_MOD_PUBLIC]] mongo {

/**
 * Blocks until the storage engine's lastStableRecoveryTimestamp has advanced to at least
 * 'atClusterTime'. Returns immediately if the persistence provider does not support waiting for the
 * lastStableRecoveryTimestamp for read concern.
 */
namespace internal {
void waitForLastStableRecoveryTimestamp(OperationContext* opCtx,
                                        const rss::PersistenceProvider& persistenceProvider,
                                        StorageEngine* storageEngine,
                                        const Timestamp& atClusterTime);
}  // namespace internal

}  // namespace mongo
