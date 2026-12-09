/**
 * Test that variable-type fields are found correctly in timeseries collections.
 *
 * @tags: [
 *   uses_explain,
 *   # Explain of a resolved view must be executed by mongos.
 *   directly_against_shardsvrs_incompatible,
 *   # This test depends on certain writes ending up in the same bucket. Stepdowns and tenant
 *   # migrations may result in writes splitting between two primaries, and thus different buckets.
 *   does_not_support_stepdowns,
 *   # Requires pipeline optimization to run in order to produce expected explain output
 *   requires_pipeline_optimization,
 *   # We need a timeseries collection.
 *   requires_timeseries,
 * ]
 */

import {getAggPlanStages, getQueryPlanners} from "jstests/libs/query/analyze_plan.js";

const timeFieldName = "time";

/*
 * Creates a collection, populates it with `docs`, runs the `query` and ensures that the result set
 * is equal to `results`.
 */
function runTest(docs, query, results) {
    // Setup our DB & our collections.
    const tsColl = db.getCollection(jsTestName());
    tsColl.drop();

    assert.commandWorked(
        db.createCollection(tsColl.getName(), {timeseries: {timeField: timeFieldName}}),
    );

    // Populate the collection with documents.
    docs.forEach((d) => tsColl.insert(Object.assign({[timeFieldName]: new Date("2021-01-01")}, d)));

    // Construct our pipelines for later use.
    const pipeline = [{$match: query}, {$sort: {_id: 1}}, {$project: {_id: 0, time: 0}}];

    // Check that the result is in the result set.
    assert.docEq(results, tsColl.aggregate(pipeline).toArray());
    // Sneak in some basic coverage of the count() command.
    assert.eq(results.length, tsColl.count(query));

    // Ensure the $type operator was not used in the rewritten bucket-level predicate (pushed down
    // into each node's query planner) or in the $_internalUnpackBucket stages. The explain helpers
    // handle every explain format (unsharded, single shard, multiple shards).
    const explain = tsColl.explain().aggregate(pipeline);
    const queryPlanners = getQueryPlanners(explain);
    assert.gt(queryPlanners.length, 0, "No query planner found in explain", {explain});
    const unpackStages = getAggPlanStages(explain, "$_internalUnpackBucket");
    // Recursively walks objects and arrays (for arrays, Object.values() yields the elements).
    const noTypeExpression = (obj) => {
        if (typeof obj === "object" && obj != null) {
            assert(!Object.keys(obj).includes("$type"), "Unexpected $type in explain", {explain});
            for (const v of Object.values(obj)) {
                noTypeExpression(v);
            }
        }
    };
    noTypeExpression(queryPlanners);
    noTypeExpression(unpackStages);
}

// 'a.b' is missing in the bounds even though it appears in the events.
runTest([{a: 1}, {a: {b: 3}}, {a: new Date("2021-01-01")}], {"a.b": {$gt: 2}}, [{a: {b: 3}}]);

// 'a.b' is missing in the bounds even though it appears in the events. The bounds it is missing
// in are arrays on both sides.
runTest([{a: [1]}, {a: [{b: 3}]}, {a: [new Date("2021-01-01")]}], {"a.b": {$gt: 2}}, [
    {a: [{b: 3}]},
]);

// 'a.b' appears in the bounds which are arrays. But it doesn't appear not in every pair of bounds.
// And the relevant value of 'a.b' does not appear in the bounds despite being present in the
// events.
runTest([{a: [1]}, {a: [{b: 3}]}, {a: [new Date("2021-01-01"), {b: 1}]}], {"a.b": {$gt: 2}}, [
    {a: [{b: 3}]},
]);

// 'a.b' appears in the bounds but not the relevant side of the bounds.
runTest([{a: 1}, {a: {b: 1}}], {"a.b": {$lt: 2}}, [{a: {b: 1}}]);

// We query the upper bound for 'a.b', but 'a.b' only appears in the lower bound.
runTest([{a: {b: 3}}, {a: {b: [1, 2]}}], {"a.b": {$gte: 3}}, [{a: {b: 3}}]);

// We query the lower bound for 'a.b', but 'a.b' only appears in the upper bound.
runTest([{a: {b: 4}}, {a: {b: [1, 2]}}], {"a.b": {$lte: 3}}, [{a: {b: [1, 2]}}]);

// 'a.b' appears in the bounds but the matching values appear in neither side of the bounds.
runTest([{a: {b: 3}}, {a: {b: [1, 2]}}, {a: new Date("2021-01-01")}], {"a.b": {$eq: 2}}, [
    {a: {b: [1, 2]}},
]);

// 'a.0' doesn't appear in the bounds.
runTest(
    [
        {a: 1.7881393632457332e-7},
        {
            a: ["ya", {"b": "/lc/"}, 0.9999999701976788, 0.3044235921021081],
        },
        {a: true},
    ],
    {"a.0": {$gte: ""}},
    [{a: ["ya", {"b": "/lc/"}, 0.9999999701976788, 0.3044235921021081]}],
);

// We test arrays wrapping objects and objects wrapping arrays as different ways of achieving
// multiple bounds on 'a.b'.
runTest([{a: {b: [3, 4]}}, {a: [{b: 1}, {b: 2}]}], {"a.b": {$lt: 2}}, [{a: [{b: 1}, {b: 2}]}]);
runTest([{a: {b: [3, 4]}}, {a: [{b: 1}, {b: 2}]}], {"a.b": {$gte: 3}}, [{a: {b: [3, 4]}}]);

runTest(
    [{a: {b: [{c: 3}, {c: 4}]}}, {a: [{b: [{c: 1}, {c: 2}]}, {b: {c: 2}}]}],
    {"a.b.c": {$lt: 2}},
    [{a: [{b: [{c: 1}, {c: 2}]}, {b: {c: 2}}]}],
);
runTest(
    [{a: {b: [{c: 3}, {c: 4}]}}, {a: [{b: [{c: 1}, {c: 2}]}, {b: {c: 2}}]}],
    {"a.b.c": {$gte: 3}},
    [{a: {b: [{c: 3}, {c: 4}]}}],
);
