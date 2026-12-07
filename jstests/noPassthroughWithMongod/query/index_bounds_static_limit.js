// Validate that generic index scan is used in SBE once max limit for statically generated intervals
// is reached.
//
// @tags: [
//   # We issue 'setParameter' command which is not compatible with stepdowns.
//   does_not_support_stepdowns,
//   requires_sbe,
// ]
import {getPlanStages} from "jstests/libs/query/analyze_plan.js";
import {checkSbeFullyEnabled} from "jstests/libs/query/sbe_util.js";

if (!checkSbeFullyEnabled(db)) {
    jsTest.log.info("Skipping test: requires trySbeEngine");
    quit();
}

const coll = db.index_bounds_static_limit;
coll.drop();

assert.commandWorked(coll.createIndex({a: 1, b: 1, c: 1, d: 1, e: 1}));

// Save the old limit so it can be restored once the tests completes.
const staticLimit = db.adminCommand({
    getParameter: 1,
    internalQuerySlotBasedExecutionMaxStaticIndexScanIntervals: 1,
}).internalQuerySlotBasedExecutionMaxStaticIndexScanIntervals;

const setStaticLimit = function (limit) {
    return db.adminCommand({
        setParameter: 1,
        internalQuerySlotBasedExecutionMaxStaticIndexScanIntervals: limit,
    });
};

/**
 * Takes and output of explain("executionStats") command and verifieies whether generic or optimized
 * index scan plan used.
 * @param {*} explain - output of explain("executionStats") command.
 * @param {*} isGeneric - true if generic plan expected and false if an optimized plan expected.
 */
function assertIndexScanPlan(explain, isGeneric) {
    const stages = explain.executionStats.executionStages;
    if (isGeneric) {
        assert.neq(0, getPlanStages(stages, "ixscan_generic").length, explain);
    } else {
        assert.neq(0, getPlanStages(stages, "ixseek").length, explain);
    }
}

try {
    // Verify that when the number of statically generated single interval bounds is less than the
    // static limit, the optimized plan is used.
    const optimized = coll
        .find({a: {$in: [1, 2, 3]}, b: {$in: [10, 11, 12]}, c: {$in: [42]}, d: {$lt: 3}})
        .explain("executionStats");
    assertIndexScanPlan(optimized, /*isGeneric*/ false);

    // Verify that when the number of statically generated single interval bounds is greater than
    // the static limit, the generic plan is used.
    setStaticLimit(2);
    const generic = coll
        .find({a: {$in: [1, 2, 3]}, b: {$in: [10, 11, 12]}, c: {$in: [42]}, d: {$lt: 3}})
        .explain("executionStats");
    assertIndexScanPlan(generic, /*isGeneric*/ true);
} finally {
    setStaticLimit(staticLimit);
}
