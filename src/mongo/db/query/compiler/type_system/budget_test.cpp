// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/type_system/budget.h"

#include "mongo/db/query/compiler/parsers/matcher/parsed_match_expression_for_test.h"
#include "mongo/unittest/unittest.h"

namespace mongo::pipeline::type_system {
namespace {

TEST(TypeInferenceBudgetTest, ChargesNarrowingByMatcherAndExpressionNodes) {
    ParsedMatchExpressionForTest match{"{$or: [{a: 1}, {$expr: {$eq: ['$b', 1]}}]}"};
    TypeInferenceBudget budget{100};
    budget.setBuilding(true);
    budget.addToGraphSize(1);

    // $or, a, $expr, $eq, '$b' and 1.
    ASSERT_TRUE(budget.chargeNarrowing(*match.get()));
    ASSERT_EQ(budget.getRemaining(), 94);
}

TEST(TypeInferenceBudgetTest, ChargesStepsByGraphSize) {
    TypeInferenceBudget budget{100};
    budget.setBuilding(true);
    budget.addToGraphSize(7);

    ASSERT_TRUE(budget.charge(3));
    ASSERT_EQ(budget.getRemaining(), 79);
}

TEST(TypeInferenceBudgetTest, FailsOnceOverdrawn) {
    TypeInferenceBudget budget{100};
    budget.setBuilding(true);
    budget.addToGraphSize(10);

    ASSERT_TRUE(budget.charge(10));
    ASSERT_FALSE(budget.charge(1));
    ASSERT_FALSE(budget.charge(1));
    ASSERT_EQ(budget.getRemaining(), -10);

    budget.setBuilding(false);
    ASSERT_FALSE(budget.charge(1));
}

TEST(TypeInferenceBudgetTest, ChargesOnlyWhileBuilding) {
    TypeInferenceBudget budget{100};
    budget.addToGraphSize(10);

    ASSERT_TRUE(budget.charge(11));
    ASSERT_EQ(budget.getRemaining(), 100);
}

TEST(TypeInferenceBudgetTest, RefundsUsage) {
    TypeInferenceBudget budget{100};
    budget.setBuilding(true);
    const auto before = budget.getUsage();
    budget.addToGraphSize(10);
    ASSERT_FALSE(budget.charge(11));

    budget.refund(budget.getUsage() - before);
    ASSERT_EQ(budget.getRemaining(), 100);
    ASSERT_EQ(budget.getUsage().graphSize, 0);
}

}  // namespace
}  // namespace mongo::pipeline::type_system
