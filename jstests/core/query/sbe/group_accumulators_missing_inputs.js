/**
 * @tags: [
 *   assumes_against_mongod_not_mongos,
 *   assumes_read_concern_local,
 *   assumes_read_concern_unchanged,
 *   assumes_read_preference_unchanged,
 *   does_not_support_stepdowns,
 *   does_not_support_transactions,
 *   do_not_wrap_aggregations_in_facets,
 *   exclude_from_timeseries_crud_passthrough,
 *   incompatible_with_views,
 *   not_allowed_with_signed_security_token,
 *   requires_fcv_91,
 *   requires_non_retryable_commands,
 *   requires_pipeline_optimization,
 *   requires_sbe,
 *   uses_explain,
 * ]
 */
import {
    assertDropAndRecreateCollection,
    assertDropCollection,
} from "jstests/libs/collection_drop_recreate.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getAggPlanStages} from "jstests/libs/query/analyze_plan.js";
import {checkSbeRestrictedOrFullyEnabled} from "jstests/libs/query/sbe_util.js";

if (!checkSbeRestrictedOrFullyEnabled(db)) {
    quit();
}

describe("SBE $group accumulator memory limits", function () {
    const coll = db[jsTestName()];

    before(function () {
        assertDropAndRecreateCollection(db, coll.getName());
        assert.commandWorked(coll.insertMany(Array.from({length: 200}, (_, i) => ({g: i % 2}))));
        assert.commandWorked(coll.insertOne({g: 0, v: 1}));
    });

    after(function () {
        assertDropCollection(db, coll.getName());
    });

    function assertMissingInputsIgnored(accumulator, parameter) {
        const command = {
            aggregate: coll.getName(),
            pipeline: [{$group: {_id: "$g", values: {[accumulator]: "$v"}}}],
            allowDiskUse: true,
            cursor: {},
        };
        const previousLimit = assert.commandWorked(
            db.adminCommand({setParameter: 1, [parameter]: 256}),
        ).was;
        try {
            const explain = assert.commandWorked(
                db.runCommand({explain: command, verbosity: "queryPlanner"}),
            );
            assert.eq(1, getAggPlanStages(explain, "GROUP").length, "expected an SBE group", {
                explain,
            });
            const result = assert.commandWorked(db.runCommand(command));
            assert.sameMembers(
                [
                    {_id: 0, values: [1]},
                    {_id: 1, values: []},
                ],
                result.cursor.firstBatch,
            );
        } finally {
            assert.commandWorked(db.adminCommand({setParameter: 1, [parameter]: previousLimit}));
        }
    }

    it("$push does not charge for missing inputs", function () {
        assertMissingInputsIgnored("$push", "internalQueryMaxPushBytes");
    });

    it("$addToSet does not charge for missing inputs", function () {
        assertMissingInputsIgnored("$addToSet", "internalQueryMaxAddToSetBytes");
    });
});
