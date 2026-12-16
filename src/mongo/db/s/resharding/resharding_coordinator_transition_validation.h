// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/db/global_catalog/type_collection.h"
#include "mongo/db/s/resharding/coordinator_document_gen.h"
#include "mongo/db/s/resharding/resharding_transition_check.h"

#include <cstdint>
#include <map>

#include <boost/optional.hpp>

namespace mongo {

/**
 * Runtime state the coordinator gathers for transition checks.
 */
struct CoordinatorTransitionFacts {
    bool canEnterCritical = false;
    // Post only. Set by the preparing-to-donate call site from its local zones vector.
    boost::optional<int64_t> expectedTempZoneCount;
    // Post only. Local config reads taken after the transition commits.
    boost::optional<CollectionType> originalColl;
    boost::optional<CollectionType> tempColl;
    bool tempChunksExist = false;
    bool sourceChunksExist = false;
    int64_t tempTagsCount = 0;
    // Pre only, committing. True if the critical section timeout callback was scheduled. The
    // validator does not check that it is pending: a callback that fires aborts the operation.
    bool criticalSectionTimeoutScheduled = false;
    // Post only, initializing. True if the coordinator document written promise is fulfilled with
    // success, which happens once the initial coordinator document exists.
    bool coordinatorDocWrittenFulfilled = false;
};

struct CoordinatorPreTransitionInput {
    const ReshardingCoordinatorDocument& before;
    const ReshardingCoordinatorDocument& proposed;
    CoordinatorTransitionFacts facts;
};

struct CoordinatorPostTransitionInput {
    const ReshardingCoordinatorDocument& before;
    const ReshardingCoordinatorDocument& proposed;
    // Unset if the coordinator document is removed.
    const boost::optional<ReshardingCoordinatorDocument>& durable;
    CoordinatorTransitionFacts facts;
};

ConstraintResult validateCoordinatorPreTransition(const CoordinatorPreTransitionInput& input);

ConstraintResult validateCoordinatorPostTransition(const CoordinatorPostTransitionInput& input);

/**
 * Count fields are written by DAO calls that are not state transitions. These validate the
 * post-image the DAO wrote; `before` is the document held before the write.
 */
Status validateCoordinatorDocumentsToCopyWrite(const ReshardingCoordinatorDocument& before,
                                               const ReshardingCoordinatorDocument& after,
                                               const std::map<ShardId, int64_t>& documentsToCopy);

Status validateCoordinatorDonorDocumentsFinalWrite(const ReshardingCoordinatorDocument& before,
                                                   const ReshardingCoordinatorDocument& after,
                                                   const std::map<ShardId, int64_t>& deltas);

Status validateCoordinatorRecipientDocumentsFinalWrite(const ReshardingCoordinatorDocument& before,
                                                       const ReshardingCoordinatorDocument& after,
                                                       const std::map<ShardId, int64_t>& deltas);

}  // namespace mongo
