/**
 * Verifies the behavior of hybrid parallel collection scans where only a prefix of the plan runs in parallel.
 *
 * @tags: [
 * requires_sbe,
 * ]
 */

import {flattenQueryPlanTree, getPlanStage} from "jstests/libs/query/analyze_plan.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";

describe("hybrid parallel collection scans", function () {
    let conn;
    let db;
    let coll;

    const filter = {a: {$gte: 0}};

    function parallelPlanner(cursor) {
        return cursor.explain().queryPlanner.parallelPlanner;
    }

    before(function () {
        conn = MongoRunner.runMongod({
            setParameter: {
                internalQueryFrameworkControl: "trySbeEngine",
                internalQueryEnableParallelQuery: true,
                internalQueryMaxDegreeOfParallelism: 4,
                internalQueryParallelQueryMinCollectionSizeBytes: 0,
            },
        });
        db = conn.getDB(jsTestName());
        coll = db.coll;
        assert.commandWorked(coll.insert([{a: 1}, {a: 2}]));
    });

    after(function () {
        MongoRunner.stopMongod(conn);
    });

    describe("when only a prefix of the plan is parallel", function () {
        // Asserts that the parallel plan is 'stages', listed from the leaf up. Returns the planner
        // section and the gather.
        function assertPlanShape(cursor, stages) {
            const planner = parallelPlanner(cursor);
            assert.eq("parallel", planner.decision, "unexpected decision", {planner});
            assert.eq("passedHeuristicGates", planner.reason, "unexpected reason", {planner});
            assert.eq(stages, flattenQueryPlanTree(planner.parallelPlan), "unexpected plan shape", {
                planner,
            });
            return {planner, gather: getPlanStage(planner.parallelPlan, "EXCHANGE")};
        }

        it("runs a projection on the workers and keeps the sort above the gather", function () {
            assertPlanShape(coll.find(filter, {a: 1, _id: 0}).sort({a: -1}), [
                "COLLSCAN",
                "PROJECTION_SIMPLE",
                "EXCHANGE",
                "SORT",
            ]);
        });

        it("keeps a blocking sort above the gather, without a distribution", function () {
            const kDistribution = "distribution";
            const {planner, gather} = assertPlanShape(coll.find(filter).sort({a: -1}), [
                "COLLSCAN",
                "EXCHANGE",
                "SORT",
            ]);
            assert(
                !planner.parallelPlan.hasOwnProperty(kDistribution),
                "expected no distribution on the serial root",
                {planner},
            );
            assert.docEq(
                {type: "unpartitioned"},
                gather[kDistribution],
                "unexpected distribution",
                {
                    planner,
                },
            );
        });
    });
});
