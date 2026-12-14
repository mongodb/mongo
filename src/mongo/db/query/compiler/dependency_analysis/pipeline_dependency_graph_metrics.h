// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/util/system_tick_source.h"

#include <cstdint>

namespace mongo::pipeline::dependency_graph {

/**
 * Cumulative type inference metrics shared by a graph and its subpipeline graphs.
 * These metrics will include the recomputation of the graph and any additional time spent there.
 */
struct Metrics {
    /**
     * The supplied clock must outlive type inference.
     */
    explicit Metrics(TickSource& tickSource = *globalSystemTickSource())
        : tickSource(&tickSource) {}

    /**
     * Returns all the time tracked for type inference.
     */
    uint64_t getTypeTimeMicros() const {
        // TODO(SERVER-139315): Also report time spent on type inference for computed expressions.
        return typeNarrowingTimeMicros;
    }

    /**
     * Returns the number of type inference requests, whether or not they produced a narrower type.
     */
    uint64_t getNumTypeRequests() const {
        // TODO(SERVER-139315): Also count computed expressions.
        return numTypeNarrowingRequests;
    }

    /**
     * Returns the number of type inference requests that produced a narrower result. This is a
     * subset of getNumTypeRequests().
     */
    uint64_t getNumEffectiveTypeRequests() const {
        // TODO(SERVER-139315): Also count computed expressions.
        return numEffectiveTypeNarrowingRequests;
    }

    /**
     * Returns the number of type inference requests that produced a narrower result which
     * specifically excluded arrays. This is a subset of getNumEffectiveTypeRequests().
     */
    uint64_t getNumEffectiveNonArrayTypeRequests() const {
        // TODO(SERVER-139315): Also count computed expressions.
        return numEffectiveNonArrayTypeNarrowingRequests;
    }

    /**
     * The cumulative time spent doing type inference from $match stages.
     */
    uint64_t typeNarrowingTimeMicros{0};

    /**
     * Number of times type inference from $match stages was applied for an arrayness or type
     * query. This counts for external (canPathBeArray, getPathType) and internal requests (e.g. if
     * we need to determine arrayness or type for a path to build the graph).
     */
    uint64_t numTypeNarrowingRequests{0};

    /**
     * Number of times type inference from $match stages was applied for an arrayness or type query
     * and produced a narrower result (e.g. ruled out arrayness or narrower type). This is a
     * subset of numTypeNarrowingRequests.
     */
    uint64_t numEffectiveTypeNarrowingRequests{0};

    /**
     * Number of times type inference from $match stages was applied for an arrayness or type query
     * and produced a narrower result which specifically excluded arrays as a type. This is a subset
     * of numTypeNarrowingRequests, and of numEffectiveTypeNarrowingRequests (which counts whether
     * any type was removed).
     */
    uint64_t numEffectiveNonArrayTypeNarrowingRequests{0};

    /**
     * Non-owning clock for measuring elapsed inference time.
     */
    TickSource* tickSource;
};

}  // namespace mongo::pipeline::dependency_graph
