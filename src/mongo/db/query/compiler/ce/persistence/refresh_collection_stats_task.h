// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/query/compiler/ce/persistence/psame_task.h"
#include "mongo/util/modules.h"
#include "mongo/util/uuid.h"

namespace mongo {

/**
 * Asks PSAME to refresh every statistic persisted for a collection.
 */
class [[MONGO_MOD_PUBLIC]] RefreshCollectionStatsTask final : public PSAMETask {
public:
    explicit RefreshCollectionStatsTask(const UUID& collectionUuid)
        : _collectionUuid(collectionUuid) {}

    const UUID& collectionUuid() const {
        return _collectionUuid;
    }

private:
    const UUID _collectionUuid;
};

}  // namespace mongo
