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

describe("$sort on a subfield of the joined document after $lookup and $unwind", function () {
    const coll = db[jsTestName()];
    const first = {_id: 1, localId: 3, ranks: [{rank: 1}, {rank: 10}]};
    const second = {_id: 2, localId: 1, ranks: [{rank: 5}]};
    const third = {_id: 3, localId: 2, ranks: [{rank: 5}]};

    before(function () {
        coll.drop();
        assert.commandWorked(coll.insertMany([first, second, third]));
        assert.commandWorked(coll.createIndex({localId: 1}));
    });

    after(function () {
        coll.drop();
    });

    function assertSorted(suffix, toResult) {
        const options = {hint: {_id: 1}};
        runWithParamsAllNonConfigNodes(db, {internalQueryFrameworkControl: "trySbeEngine"}, () => {
            for (const [sort, order] of [
                [{"joined._id": -1}, [third, second, first]],
                [{"joined.ranks.rank": -1, _id: 1}, [first, second, third]],
            ]) {
                const pipeline = [
                    {
                        $lookup: {
                            from: coll.getName(),
                            localField: "_id",
                            foreignField: "localId",
                            as: "joined",
                        },
                    },
                    {$unwind: "$joined"},
                    {$project: {joined: 1}},
                    ...suffix(sort),
                ];
                const explain = assert.commandWorked(
                    coll.explain("queryPlanner").aggregate(pipeline, options),
                );
                assert(aggPlanHasStage(explain, "EQ_LOOKUP_UNWIND"), "expected SBE lookup-unwind", {
                    explain,
                });
                assert(aggPlanHasStage(explain, "SORT"), "expected SBE sort", {explain});
                const expected = toResult(order);
                const actual = coll.aggregate(pipeline, options).toArray();
                assert.eq(expected.length, actual.length, "unexpected result count after $lookup", {
                    sort,
                });
                for (const [index, doc] of expected.entries()) {
                    assert.docEq(doc, actual[index], "unexpected document after $lookup", {
                        sort,
                        index,
                    });
                }
            }
        });
    }

    it("sorts above $set", function () {
        assertSorted(
            (sort) => [{$set: {doc: "$$ROOT"}}, {$sort: sort}, {$replaceWith: "$doc"}],
            (order) => order.map((joined) => ({_id: joined.localId, joined})),
        );
    });

    it("sorts directly above an inclusion $project", function () {
        assertSorted(
            (sort) => [{$sort: sort}, {$group: {_id: null, ids: {$push: "$joined._id"}}}],
            (order) => [{_id: null, ids: order.map((joined) => joined._id)}],
        );
    });
});
