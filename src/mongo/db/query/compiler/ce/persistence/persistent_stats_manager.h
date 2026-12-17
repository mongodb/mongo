// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status_with.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/psame_parameters_gen.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/db/server_parameter.h"
#include "mongo/db/server_parameter_with_storage.h"
#include "mongo/db/version_context.h"
#include "mongo/util/modules.h"

#include <boost/optional/optional.hpp>

namespace mongo {

/**
 * Returns whether PSAME and persistent statistics are enabled for this operation and PSAME is
 * enabled in the cluster configuration.
 */
[[MONGO_MOD_OPEN]] inline bool isPSAMEEnabled(OperationContext* opCtx) {
    return feature_flags::gFeatureFlagPSAME.checkEnabled() &&
        // Defaulting to the last FCV when uninitialized to avoid tassertion when this is checked
        // and FCV is not yet initialized.
        feature_flags::gFeatureFlagPersistentStats.isEnabledUseLastLTSFCVWhenUninitialized(
            VersionContext::getDecoration(opCtx),
            serverGlobalParams.featureCompatibility.acquireFCVSnapshot()) &&
        ServerParameterSet::getClusterParameterSet()
            ->get<ClusterParameterWithStorage<PSAMEConfiguration>>("persistentStatsAutomation")
            ->getValue()
            .getEnabled();
}

/**
 * API between PSAME and the specifics of each persistent statistic, with one implementation per
 * statistic kind. 'StatSpec' describes a statistic of that kind, 'Stat' is its value and
 * 'RefreshSummary' is what a refresh reports about the value it persisted.
 */
template <typename StatSpec, typename Stat, typename RefreshSummary>
class [[MONGO_MOD_OPEN]] PersistentStatsManager {
public:
    virtual ~PersistentStatsManager() = default;

    /**
     * Returns the statistic described by 'spec', or none if it cannot be served. 'collections'
     * holds the caller's acquisitions the statistic is loaded against.
     */
    virtual boost::optional<Stat> tryLoad(OperationContext* opCtx,
                                          const MultipleCollectionAccessor& collections,
                                          const StatSpec& spec) = 0;

    /**
     * Computes the statistic described by 'spec' and persists it, replacing the persisted one.
     */
    virtual StatusWith<RefreshSummary> refresh(OperationContext* opCtx, const StatSpec& spec) = 0;

    /**
     * Refreshes every statistic of this kind persisted for the collection.
     */
    virtual Status refreshAllStatsForColl(OperationContext* opCtx,
                                          const NamespaceStringOrUUID& nssOrUUID) = 0;

    // TODO SERVER-134539: Add deleteAllStatsForColl(UUID) -> Status to delete every statistic
    // persisted for a dropped collection.

    // TODO SERVER-139539: Add ensureOnlyStatsFromColls(std::vector<UUID>) -> Status for the sweep
    // task to delete the statistics of every collection not listed.
};

}  // namespace mongo
