// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/type_system/budget.h"

#include "mongo/db/matcher/expression.h"
#include "mongo/db/matcher/expression_expr.h"
#include "mongo/db/matcher/expression_visitor.h"
#include "mongo/db/pipeline/expression.h"
#include "mongo/db/pipeline/expression_walker.h"
#include "mongo/db/query/tree_walker.h"

namespace mongo::pipeline::type_system {
namespace {

struct ExpressionNodeCounter {
    void preVisit(const Expression*) {
        ++count;
    }

    int64_t count = 0;
};

struct MatchNodeCounter : public SelectiveMatchExpressionVisitorBase<true> {
    using SelectiveMatchExpressionVisitorBase<true>::visit;

    void preVisit(const MatchExpression* expr) {
        ++count;
        expr->acceptVisitor(this);
    }

    void inVisit(long, const MatchExpression*) {}
    void postVisit(const MatchExpression*) {}

    void visit(const ExprMatchExpression* expr) final {
        ExpressionNodeCounter counter;
        expression_walker::walk<const Expression>(expr->getExpression().get(), &counter);
        count += counter.count;
    }

    int64_t count = 0;
};

}  // namespace

bool TypeInferenceBudget::chargeNarrowing(const MatchExpression& expr) {
    if (!_building || getRemaining() < 0) {
        return getRemaining() >= 0;
    }
    MatchNodeCounter counter;
    tree_walker::walk<true, MatchExpression>(&expr, &counter);
    return charge(counter.count);
}

}  // namespace mongo::pipeline::type_system
