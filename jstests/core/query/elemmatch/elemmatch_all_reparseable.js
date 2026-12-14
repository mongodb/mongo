/**
 * Regression test to ensure we correctly reparse $all.
 *
 * @tags: [
 *   uses_explain,
 *   not_allowed_with_signed_security_token,
 *   does_not_support_stepdowns,
 *   config_shard_incompatible,
 *   incompatible_with_initial_sync,
 * ]
 */

import {getQueryPlanner} from "jstests/libs/query/analyze_plan.js";
import {runWithKnobs} from "jstests/libs/query/knob_utils.js";

const coll = db.c;
coll.drop();

assert.commandWorked(
    coll.insertMany([
        {_id: 0, x: [3, 3]},
        {_id: 1, x: [3]},
        {_id: 2, x: [3, 5]},
        {_id: 3, x: [{}, {}]},
        {_id: 4, x: ["ab", "bb"]},
        {_id: 5, x: ["bc"]},
        {_id: 6, x: [7, "ab"]},
        {_id: 7, x: [[10, -5]]},
        {_id: 8, x: [[{y: 1}, {y: 2}]]},
        {_id: 9, x: [[{y: 1}, 9]]},
        {_id: 10, x: [[{y: {z: 1}}]]},
        {_id: 11, x: [[9, "ab"]]},
        {_id: 12, x: [[[10]]]},
    ]),
);

function runTest() {
    {
        const filter = {x: {$elemMatch: {$all: [3, 5]}}};
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 0);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
    {
        const filter = {x: {$elemMatch: {$all: [3, 3]}}};
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 3);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
    {
        const filter = {x: {$elemMatch: {$all: [3, 3], $gte: 3}}};
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 3);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
    {
        const filter = {x: {$elemMatch: {$all: [/^a/, /b$/]}}};
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 2);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
    {
        const filter = {x: {$elemMatch: {$all: ["ab", /a/]}}};
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 2);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
    {
        const filter = {x: {$elemMatch: {$all: [{$elemMatch: {$gt: 5}}, {$elemMatch: {$lt: 0}}]}}};
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 1);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
    {
        const filter = {x: {$elemMatch: {$all: [{$elemMatch: {y: 1}}, {$elemMatch: {y: 2}}]}}};
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 1);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
    {
        const filter = {x: {$elemMatch: {$all: [{$elemMatch: {y: 1}}, {$elemMatch: {$gt: 5}}]}}};
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 1);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
    {
        const filter = {x: {$elemMatch: {$all: [{$elemMatch: {$gt: 5}}]}}};
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 3);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
    {
        const filter = {x: {$elemMatch: {$all: [{$elemMatch: {}}]}}};
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 4);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
    {
        const filter = {
            x: {$elemMatch: {$all: [{$elemMatch: {$all: [{$elemMatch: {$gt: 5}}]}}]}},
        };
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 1);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
    {
        const filter = {x: {$elemMatch: {$all: [{$elemMatch: {"y.z": 1}}]}}};
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 1);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
    {
        const filter = {
            x: {$elemMatch: {$all: [{$elemMatch: {$gt: 5}}, {$elemMatch: {$all: [/a/]}}]}},
        };
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 1);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
    {
        const filter = {x: {$elemMatch: {$all: []}}};
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 0);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
    {
        const filter = {x: {$elemMatch: {}}};
        const parsedQuery = getQueryPlanner(coll.find(filter).explain()).parsedQuery;
        assert.eq(coll.find(filter).itcount(), 7);
        assert.eq(coll.find(filter).itcount(), coll.find(parsedQuery).itcount(), parsedQuery);
    }
}

// Validate with query stats off (this relies on correct reparsing!).
runWithKnobs(db, runTest, {internalQueryStatsRateLimit: 0, internalQueryStatsSampleRate: 0});
// Now repeat with whatever the default setting is.
runTest();

// $match optimizations (e.g. swapping past $group) serialize and re-parse the match expression.
{
    coll.insertMany([{a: [3, 5]}, {a: ["ab"]}]);
    const pipelines = [
        [{$group: {_id: "$a"}}, {$match: {_id: {$elemMatch: {$all: [3, 3]}}}}],
        [{$group: {_id: "$a"}}, {$match: {_id: {$elemMatch: {$all: [/^a/, /b$/]}}}}],
    ];
    assert.eq(coll.aggregate(pipelines[0]).toArray().length, 1);
    assert.eq(coll.aggregate(pipelines[1]).toArray().length, 1);
}
