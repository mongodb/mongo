// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include <cstdint>
#include <utility>

namespace mongo {
class MatchExpression;
}  // namespace mongo

namespace mongo::pipeline::type_system {

using CostUnit = int64_t;

/**
 * Limits type inference over a dependency graph and its subpipeline graphs.
 *
 * We do not measure time. We count inference steps and multiply each by the graph size at that
 * moment, as if every step walked all type information in the graph. We do this to get a
 * worst-case cost, an overestimate of the real work.
 *
 * Because each charge uses the size at that moment, refunds must be issued in reverse order of the
 * charges.
 *
 * The budget has two modes, building and querying, selected by setBuilding(). While building we
 * accumulate cost, while querying we do not. Once the budget is overdrawn we stop counting, and
 * every later charge fails in both modes, so the caller has to fall back to a less precise type.
 */
class TypeInferenceBudget final {
public:
    struct Usage final {
        /**
         * The sum of steps times 'graphSize' at the time of each charge.
         */
        CostUnit cost = 0;
        /**
         * Total size in bytes of the stages and expressions which may be considered for type
         * inference.
         */
        int64_t graphSize = 0;

        Usage operator-(const Usage& other) const {
            return {cost - other.cost, graphSize - other.graphSize};
        }
    };

    explicit TypeInferenceBudget(CostUnit limit) : _limit(limit) {}

    CostUnit getRemaining() const {
        return _limit - _usage.cost;
    }

    const Usage& getUsage() const {
        return _usage;
    }

    /// Returns the previous value.
    bool setBuilding(bool building) {
        return std::exchange(_building, building);
    }

    /// Returns false once 'steps' overdraw the budget, and for every later charge.
    bool charge(int64_t steps) {
        if (_building && getRemaining() >= 0) {
            _usage.cost += steps * _usage.graphSize;
        }
        return getRemaining() >= 0;
    }

    /// Charges a step for each matcher node, including the aggregation expression nodes of $expr.
    bool chargeNarrowing(const MatchExpression& expr);

    /// Adds a $match of 'bytes', charged as one narrowing to bound the cost of later queries.
    void addMatch(const MatchExpression& expr, int64_t bytes) {
        addToGraphSize(bytes);
        chargeNarrowing(expr);
    }

    void addToGraphSize(int64_t bytes) {
        _usage.graphSize += bytes;
    }

    void refund(const Usage& usage) {
        _usage = _usage - usage;
    }

private:
    CostUnit _limit;
    Usage _usage;
    bool _building = false;
};

}  // namespace mongo::pipeline::type_system
