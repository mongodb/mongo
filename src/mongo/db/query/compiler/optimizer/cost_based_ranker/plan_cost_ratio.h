// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/query/compiler/optimizer/cost_based_ranker/estimates.h"
#include "mongo/util/modules.h"

#include <algorithm>
#include <limits>
#include <vector>

#include <boost/optional/optional.hpp>

namespace mongo {

struct AdjacentPlanCostRatios {
    // Overall separation of the ranking.
    double average;
    // The pair most likely to flip on estimation error.
    double minimum;
};

/**
 * Computes the ratios between neighboring candidate plan costs, after sorting the costs in
 * ascending order, and returns their average and their minimum:
 *
 *     ratios[i - 1] = costs[i] / costs[i - 1] for i in [1, n)
 *
 * A ratio of 1 means the two neighboring costs are equal; larger values mean a clearer separation.
 * A pair of zero costs counts as a ratio of 1, while a positive cost above a zero cost has no
 * finite ratio and yields +infinity.
 *
 * Returns boost::none when the invocation is not eligible for a sample: fewer than two candidates
 * were ranked, or any candidate could not be costed (inestimable candidates are never assigned a
 * synthetic cost).
 */
inline boost::optional<AdjacentPlanCostRatios> adjacentPlanCostRatios(
    const std::vector<boost::optional<cost_based_ranker::CostEstimate>>& candidateCosts) {
    if (candidateCosts.size() < 2) {
        return boost::none;
    }

    std::vector<double> costs;
    costs.reserve(candidateCosts.size());
    for (const auto& cost : candidateCosts) {
        if (!cost.has_value()) {
            return boost::none;
        }
        costs.push_back(cost->toDouble());
    }
    std::sort(costs.begin(), costs.end());

    auto ratioSum = 0.0;
    auto minRatio = std::numeric_limits<double>::infinity();
    for (size_t i = 1; i < costs.size(); ++i) {
        const auto lowerCost = costs[i - 1];
        const auto higherCost = costs[i];
        double ratio;
        if (lowerCost > 0.0) {
            // Common case: both costs are strictly positive, so the division is finite
            // (or overflows to +infinity, which is the intended "unbounded separation" signal).
            ratio = higherCost / lowerCost;
        } else if (higherCost > 0.0) {
            // Zero-cost candidate paired with any positive-cost candidate: no finite upper bound
            // on their separation, so report +infinity.
            ratio = std::numeric_limits<double>::infinity();
        } else {
            // Both candidates tie at zero cost — the ranking could not separate them at all,
            // which we report as a ratio of 1 (equal).
            ratio = 1.0;
        }
        ratioSum += ratio;
        minRatio = std::min(minRatio, ratio);
    }

    return AdjacentPlanCostRatios{ratioSum / static_cast<double>(costs.size() - 1), minRatio};
}

}  // namespace mongo
