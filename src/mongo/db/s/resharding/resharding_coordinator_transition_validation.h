// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/global_catalog/type_collection.h"
#include "mongo/db/s/resharding/coordinator_document_gen.h"
#include "mongo/db/s/resharding/resharding_transition_check.h"

#include <cstdint>

#include <boost/optional.hpp>

namespace mongo {

/**
 * In-memory state the coordinator knew when it decided to transition, not persisted in the
 * coordinator document.
 */
struct CoordinatorTransitionFacts {
    bool canEnterCritical = false;
    // Post only. Set by the preparing-to-donate call site from its local zones vector.
    boost::optional<int64_t> expectedTempZoneCount;
};

struct CoordinatorPreTransitionInput {
    const ReshardingCoordinatorDocument& before;
    const ReshardingCoordinatorDocument& proposed;
    CoordinatorTransitionFacts facts;
};

/**
 * Local config reads taken after a transition commits.
 */
struct CoordinatorCatalogSnapshot {
    boost::optional<ReshardingCoordinatorDocument> durableDoc;
    boost::optional<CollectionType> originalColl;
    boost::optional<CollectionType> tempColl;
    bool tempChunksExist = false;
    bool sourceChunksExist = false;
    int64_t tempTagsCount = 0;
};

struct CoordinatorPostTransitionInput {
    const ReshardingCoordinatorDocument& before;
    const ReshardingCoordinatorDocument& proposed;
    const CoordinatorCatalogSnapshot& catalog;
    CoordinatorTransitionFacts facts;
};

ConstraintResult validateCoordinatorPreTransition(const CoordinatorPreTransitionInput& input);

ConstraintResult validateCoordinatorPostTransition(const CoordinatorPostTransitionInput& input);

}  // namespace mongo
