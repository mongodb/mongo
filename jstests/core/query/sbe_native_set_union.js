/**
 * Verify that $setUnion uses a native SBE group accumulator.
 *
 * @tags: [
 *   uses_explain,
 *   requires_sbe,
 *   cannot_run_during_upgrade_downgrade,
 *   does_not_support_stepdowns,
 *   does_not_support_transactions,
 *   requires_fcv_91,
 *   exclude_from_timeseries_crud_passthrough,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getEngine, getNestedProperties, getQueryPlanners} from "jstests/libs/query/analyze_plan.js";

describe("Native SBE $setUnion accumulator", function () {
    const coll = db[jsTestName()];

    before(function () {
        coll.drop();
        assert.commandWorked(coll.insertMany([{values: [1, 2]}, {values: [2, 3]}]));
    });

    after(function () {
        coll.drop();
    });

    it("uses the native accumulator and deduplicates its inputs", function () {
        const pipeline = [{$group: {_id: null, values: {$setUnion: "$values"}}}];
        const explain = assert.commandWorked(coll.explain().aggregate(pipeline));
        assert.eq(getEngine(explain), "sbe", "Expected SBE execution", {explain});
        const plans = getQueryPlanners(explain).flatMap((qp) =>
            getNestedProperties(qp, "slotBasedPlan"),
        );
        assert.gt(plans.length, 0, "Expected an SBE plan", {explain});
        assert(
            plans.every((plan) => plan.stages.includes("_internalSetUnion")),
            "Expected the native $setUnion accumulator",
            {explain},
        );

        const results = coll.aggregate(pipeline).toArray();
        assert.eq(results.length, 1);
        assert.sameMembers(results[0].values, [1, 2, 3]);
    });
});
