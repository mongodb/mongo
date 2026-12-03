// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/namespace_string.h"
#include "mongo/db/query/compiler/ce/persistence/persistent_stats_config_gen.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/estimates.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/modules.h"
#include "mongo/util/string_map.h"
#include "mongo/util/uuid.h"

#include <cstddef>

#include <boost/optional/optional.hpp>

namespace mongo {

class QueryKnobConfiguration;

namespace ce {

using CardinalityEstimate = mongo::cost_based_ranker::CardinalityEstimate;

/**
 * Describes a unique sample.
 */
struct SampleSpec {
    // Collection the sample is drawn from.
    NamespaceString nss;
    size_t requestedSampleSize;
    // Method to generate the sample with
    SamplingCEMethodEnum sampleGenerationMethod;
    // Required for a chunk sample, ignored otherwise.
    boost::optional<int> numChunks;
    // OTF or persisted. When generating a new persistent sample this must be OTF.
    SamplingSourceEnum samplingSource;
    // Top-level fields to include in the sample. Empty means the whole document is sampled.
    StringSet topLevelSampleFieldNames;
    // Set only when drawing a new sample to persist: the source collection must have the same UUID.
    boost::optional<UUID> expectedUuid;
};

/**
 * Builds the spec for drawing a new sample of 'nss' to persist.
 */
SampleSpec makePersistentSampleRequestSpec(const NamespaceString& nss,
                                           const UUID& expectedUuid,
                                           size_t requestedSampleSize);

/**
 * Converts a SamplingCEMethodEnum value into its equivalent SamplingTechniqueEnum value.
 * TODO SERVER-129240: Remove this helper once types are unified.
 */
inline SamplingTechniqueEnum samplingMethodToTechnique(SamplingCEMethodEnum samplingMethod) {
    switch (samplingMethod) {
        case SamplingCEMethodEnum::kRandom:
            return SamplingTechniqueEnum::kRandom;
        case SamplingCEMethodEnum::kChunk:
            return SamplingTechniqueEnum::kChunk;
        default:
            MONGO_UNREACHABLE;
    }
}

/**
 * The sampling technique a sample with the given spec should be generated with, accounting for
 * test-only overrides and samples that cover the whole collection. 'collectionCard' is the
 * cardinality of the collection the sample is drawn from.
 */
SamplingTechniqueEnum resolveSamplingTechnique(const SampleSpec& spec, size_t collectionCard);

/**
 * Sample size implied by the relevant knobs. Unless overridden, calculated from the confidence
 * interval and margin of error:
 * n = Z^2 / W^2
 * where Z is the z-score for the confidence interval and W is the width of the confidence
 * interval, W = 2 * MoE.
 */
size_t calculateSampleSize(const QueryKnobConfiguration& qkc);

/**
 * Chooses the maximum of the CBR and JOO sample sizes, which are taken from 'config' when set and
 * from knobs otherwise.
 */
size_t calculatePersistentSampleSize(const boost::optional<PersistentStatsConfig>& config,
                                     const QueryKnobConfiguration& qkc);

/**
 * The size of the sample the CBR should draw from 'collection': the 'sampleSize' configured on the
 * collection when set, the knob-derived size otherwise.
 */
size_t calculateSampleSize(const QueryKnobConfiguration& qkc, const CollectionPtr& collection);

/**
 * The size of the sample the JOO should draw from 'collection': the 'joinSampleSize' configured on
 * the collection when set, the knob value otherwise.
 */
size_t calculateJoinSampleSize(const QueryKnobConfiguration& qkc, const CollectionPtr& collection);

}  // namespace ce
}  // namespace mongo
