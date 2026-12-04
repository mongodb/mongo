/**
 * Checks blueprint rewrite counts in the default SBE explain output.
 * @tags: [requires_fcv_91]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getQueryPlanner} from "jstests/libs/query/analyze_plan.js";

for (const rewrites of [false, true]) {
    describe(`SBE blueprint rewrite explain statistics, enabled=${rewrites}`, function () {
        let conn;
        let coll;

        before(function () {
            conn = MongoRunner.runMongod({
                setParameter: {
                    internalQueryFrameworkControl: "trySbeEngine",
                    featureFlagCostBasedRanker: false,
                    featureFlagSbeBlueprintRewrites: rewrites,
                },
            });
            assert.neq(null, conn);
            coll = conn.getDB("test")[jsTestName()];
            assert.commandWorked(
                coll.insertMany([
                    {a: 1, b: 2},
                    {a: 1, b: 3},
                ]),
            );
        });

        after(function () {
            MongoRunner.stopMongod(conn);
        });

        it("reports attempts and firings only when rewrites are enabled", function () {
            const explain = assert.commandWorked(
                coll.explain().aggregate([{$group: {_id: "$a", total: {$sum: "$b"}}}]),
            );
            const slotBasedPlan = getQueryPlanner(explain).winningPlan.slotBasedPlan;
            assert(slotBasedPlan, "expected an SBE plan", {explain});
            const stats = slotBasedPlan.rewriteStats;
            if (!rewrites) {
                assert.eq(undefined, stats, "disabled rewrites must not report statistics");
                return;
            }
            assert(stats, "missing blueprint rewrite statistics", {slotBasedPlan});
            assert.eq(true, stats.converged, "rewrites must converge", {stats});
            assert(stats.rules.hasOwnProperty("deadSlotElimination"), "missing rule", {stats});
            let attempts = 0;
            let firings = 0;
            for (const rule of Object.values(stats.rules)) {
                assert.gte(rule.attempts, rule.firings, "firings cannot exceed attempts", {rule});
                assert.gte(rule.firings, 0, "firings cannot be negative", {rule});
                attempts += rule.attempts.toNumber();
                firings += rule.firings.toNumber();
            }
            assert.gt(attempts, 0, "enabled rules must be attempted", {stats});
            assert.eq(NumberLong(attempts), stats.attempts, "incorrect total attempts", {stats});
            assert.eq(NumberLong(firings), stats.firings, "incorrect total firings", {stats});
        });
    });
}
