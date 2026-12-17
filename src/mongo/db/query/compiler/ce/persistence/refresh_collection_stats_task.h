// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/namespace_string.h"
#include "mongo/db/query/compiler/ce/persistence/psame_task.h"
#include "mongo/util/modules.h"

#include <utility>

namespace mongo {

/**
 * Asks PSAME to refresh every statistic persisted for a collection.
 */
class [[MONGO_MOD_PUBLIC]] RefreshCollectionStatsTask final : public PSAMETask {
public:
    explicit RefreshCollectionStatsTask(NamespaceStringOrUUID nssOrUUID)
        : _nssOrUUID(std::move(nssOrUUID)) {}

    const NamespaceStringOrUUID& nssOrUUID() const {
        return _nssOrUUID;
    }

private:
    const NamespaceStringOrUUID _nssOrUUID;
};

}  // namespace mongo
