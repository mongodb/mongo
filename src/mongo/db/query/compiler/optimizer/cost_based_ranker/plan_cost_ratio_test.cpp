// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/optimizer/cost_based_ranker/plan_cost_ratio.h"

#include "mongo/unittest/unittest.h"

#include <limits>
#include <vector>

#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

cost_based_ranker::CostEstimate makeCost(double value) {
    return {cost_based_ranker::CostType{value}, cost_based_ranker::EstimationSource::Code};
}

using Costs = std::vector<boost::optional<cost_based_ranker::CostEstimate>>;

AdjacentPlanCostRatios ratiosOf(const Costs& costs) {
    const auto ratios = adjacentPlanCostRatios(costs);
    ASSERT_TRUE(ratios.has_value());
    return *ratios;
}

TEST(AdjacentPlanCostRatioTest, SeparatedCosts) {
    // Both neighboring ratios are 2.
    const auto ratios = ratiosOf({makeCost(10.0), makeCost(20.0), makeCost(40.0)});
    ASSERT_EQ(ratios.average, 2.0);
    ASSERT_EQ(ratios.minimum, 2.0);
}

TEST(AdjacentPlanCostRatioTest, AverageAndMinimumDiffer) {
    // Ratios are 2 (10 -> 20) and 10 (20 -> 200).
    const auto ratios = ratiosOf({makeCost(10.0), makeCost(20.0), makeCost(200.0)});
    ASSERT_EQ(ratios.average, 6.0);
    ASSERT_EQ(ratios.minimum, 2.0);
}

TEST(AdjacentPlanCostRatioTest, CostsAreSortedFirst) {
    const auto ratios = ratiosOf({makeCost(200.0), makeCost(10.0), makeCost(20.0)});
    ASSERT_EQ(ratios.average, 6.0);
    ASSERT_EQ(ratios.minimum, 2.0);
}

TEST(AdjacentPlanCostRatioTest, EqualCosts) {
    const auto ratios = ratiosOf({makeCost(7.0), makeCost(7.0)});
    ASSERT_EQ(ratios.average, 1.0);
    ASSERT_EQ(ratios.minimum, 1.0);
}

TEST(AdjacentPlanCostRatioTest, ZeroCosts) {
    const auto ratios = ratiosOf({makeCost(0.0), makeCost(0.0)});
    ASSERT_EQ(ratios.average, 1.0);
    ASSERT_EQ(ratios.minimum, 1.0);
}

TEST(AdjacentPlanCostRatioTest, PositiveCostAboveZeroIsUnbounded) {
    const auto ratios = ratiosOf({makeCost(0.0), makeCost(5.0)});
    ASSERT_EQ(ratios.average, std::numeric_limits<double>::infinity());
    ASSERT_EQ(ratios.minimum, std::numeric_limits<double>::infinity());
}

TEST(AdjacentPlanCostRatioTest, UnboundedRatioDoesNotHideEqualCosts) {
    // Ratios are 1 (0 -> 0) and +infinity (0 -> 5): the minimum is still the closest pair.
    const auto ratios = ratiosOf({makeCost(0.0), makeCost(0.0), makeCost(5.0)});
    ASSERT_EQ(ratios.average, std::numeric_limits<double>::infinity());
    ASSERT_EQ(ratios.minimum, 1.0);
}

TEST(AdjacentPlanCostRatioTest, SingleCandidate) {
    ASSERT_FALSE(adjacentPlanCostRatios({makeCost(42.0)}).has_value());
}

TEST(AdjacentPlanCostRatioTest, UncostedCandidate) {
    ASSERT_FALSE(adjacentPlanCostRatios({makeCost(10.0), boost::none, makeCost(20.0)}).has_value());
}

}  // namespace
}  // namespace mongo
