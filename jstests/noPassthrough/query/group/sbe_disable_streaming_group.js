/**
 * Tests that the streaming-group knob switches an eligible SBE $group to hash aggregation.
 * @tags: [requires_fcv_91, requires_sbe]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getWinningPlanFromExplain} from "jstests/libs/query/analyze_plan.js";

describe("SBE streaming group knob", function () {
    let conn;

    before(function () {
        conn = MongoRunner.runMongod({
            setParameter: {
                featureFlagSbeStreamingGroup: true,
                internalQueryFrameworkControl: "trySbeEngine",
            },
        });
        assert.neq(null, conn, "mongod failed to start");
    });

    after(function () {
        MongoRunner.stopMongod(conn);
    });

    it("switches between streaming and hash aggregation at runtime", function () {
        const coll = conn.getDB(jsTestName()).coll;
        const hint = {a: 1};
        assert.commandWorked(coll.createIndex(hint));
        assert.commandWorked(
            coll.insertMany([
                {a: 2, v: 7},
                {a: 1, v: 3},
                {a: 1, v: 5},
            ]),
        );

        const pipeline = [{$sort: hint}, {$group: {_id: "$a", total: {$sum: "$v"}}}];
        const expected = [
            {_id: 1, total: 8},
            {_id: 2, total: 7},
        ];

        function assertGroup(expectStreaming) {
            const explain = coll.explain().aggregate(pipeline, {hint});
            const plan = getWinningPlanFromExplain(explain, true);
            assert(plan, "expected an SBE plan", {explain});
            assert.eq(expectStreaming, /\bstreaming_group\s*\[/.test(plan.stages), {plan});
            assert.eq(!expectStreaming, /\b(?:compact_)?group\s*\[/.test(plan.stages), {plan});
            assert.sameMembers(expected, coll.aggregate(pipeline, {hint}).toArray());
        }

        assertGroup(true);
        assert.commandWorked(
            conn.adminCommand({setParameter: 1, internalQuerySbeDisableStreamingGroup: true}),
        );
        assertGroup(false);
        assert.commandWorked(
            conn.adminCommand({setParameter: 1, internalQuerySbeDisableStreamingGroup: false}),
        );
        assertGroup(true);
    });
});
