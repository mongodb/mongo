/**
 * @tags: [
 *   assumes_against_mongod_not_mongos,
 *   assumes_read_concern_local,
 *   assumes_read_concern_unchanged,
 *   assumes_unsharded_collection,
 *   do_not_wrap_aggregations_in_facets,
 *   does_not_support_stepdowns,
 *   does_not_support_transactions,
 *   exclude_from_timeseries_crud_passthrough,
 *   not_allowed_with_signed_security_token,
 *   requires_fcv_91,
 *   requires_pipeline_optimization,
 *   requires_sbe,
 *   uses_explain,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {aggPlanHasStage} from "jstests/libs/query/analyze_plan.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

if (TestData.isHintsToQuerySettingsSuite) {
    jsTest.log.info(
        "Skipping test: the covered-sort regression requires an explicit command hint.",
    );
    quit();
}

describe("$sort on a dotted path through a computed array", function () {
    const coll = db[jsTestName()];

    before(function () {
        coll.drop();
        assert.commandWorked(coll.insertMany([{_id: 1}, {_id: 2}]));
    });

    after(function () {
        coll.drop();
    });

    it("sorts by the array elements and keeps a field that reads the same path", function () {
        const pipeline = [
            {$project: {a: [{b: "$_id"}]}},
            {$set: {x: "$a.b"}},
            {$sort: {"a.b": -1}},
            {$project: {_id: 0, x: 1}},
        ];
        const options = {hint: {_id: 1}};
        runWithParamsAllNonConfigNodes(db, {internalQueryFrameworkControl: "trySbeEngine"}, () => {
            const explain = assert.commandWorked(
                coll.explain("queryPlanner").aggregate(pipeline, options),
            );
            assert(aggPlanHasStage(explain, "SORT"), "expected SBE sort", {explain});
            assert.docEq([{x: [2]}, {x: [1]}], coll.aggregate(pipeline, options).toArray());
        });
    });
});
