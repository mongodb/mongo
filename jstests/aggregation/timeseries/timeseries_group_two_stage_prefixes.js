/**
 * Compares $group results on a time-series collection against the same data in a regular
 * collection. Supplements timeseries_group_aggregations.js with hand-written cases worth
 * testing.
 *
 * @tags: [
 *     requires_timeseries,
 * ]
 */

const regularColl = db[jsTestName() + "_regular"];
const tsColl = db[jsTestName() + "_ts"];
regularColl.drop();
tsColl.drop();
assert.commandWorked(
    db.createCollection(tsColl.getName(), {timeseries: {timeField: "t", metaField: "m"}}),
);

const docs = [];
const alphabet = "abcdefghijklmnopqrstuvwxyz";
let id = 0;
for (let metaIdx = 0; metaIdx < 5; metaIdx++) {
    // Mix of number and object meta values.
    const metaVal = metaIdx % 2 === 0 ? metaIdx : {metaA: metaIdx, metaB: metaIdx / 2};
    for (let i = 0; i < 10; i++) {
        docs.push({
            _id: id++,
            t: metaIdx % 3 === 0 ? new Date(-1000 * i) : new Date(1000 * i),
            m: metaVal,
            a: i,
            b: alphabet.charAt(i),
        });
    }
}
assert.commandWorked(regularColl.insert(docs));
assert.commandWorked(tsColl.insert(docs));

const epoch = new Date(0);
const metaObj = {metaA: 1, metaB: 1};
const testCases = [
    {
        name: "meta index bounds + time filter",
        pipeline: [
            {$match: {t: {$lte: epoch}, m: {$gt: metaObj}}},
            {$group: {_id: {m: "$m"}, gb: {$min: "$a"}}},
        ],
    },
    {
        name: "scalar meta index bounds + time filter",
        pipeline: [
            {$match: {t: {$gt: epoch}, m: {$lte: 3}}},
            {$group: {_id: "$t", gb: {$sum: "$a"}}},
        ],
    },
    {
        name: "meta index bounds + measurement filter",
        pipeline: [
            {$match: {m: {$lte: metaObj}, a: {$gt: 2}}},
            {$group: {_id: "$m.metaA", gb: {$avg: "$a"}}},
        ],
    },
    {
        name: "scalar meta index bounds + measurement filter",
        pipeline: [
            {$match: {m: {$gt: 3}, a: {$lte: 2}}},
            {$group: {_id: null, gb: {$topN: {n: 3, output: "$t", sortBy: {a: 1, _id: 1}}}}},
        ],
    },
    {
        name: "meta index bounds + dotted meta filter",
        pipeline: [
            {$match: {m: {$gt: metaObj}, "m.metaA": {$lte: 6}}},
            {$group: {_id: {t: "$t", m: "$m"}, gb: {$min: "$a"}}},
        ],
    },
    {
        name: "dotted meta filter + time filter",
        pipeline: [
            {$match: {t: {$gt: epoch}, "m.metaA": {$lte: 6}}},
            {$group: {_id: {$dateTrunc: {date: "$t", unit: "hour"}}, gb: {$max: "$a"}}},
        ],
    },
    {
        name: "dotted meta filter + measurement filter",
        pipeline: [
            {$match: {"m.metaA": {$lte: 6}, a: {$lte: 2}}},
            {$group: {_id: "$a", gb: {$bottom: {output: "$m.metaA", sortBy: {t: 1, _id: 1}}}}},
        ],
    },
    {
        name: "$addFields on a measurement, then $match on it",
        pipeline: [
            {$addFields: {a: 2}},
            {$match: {a: {$lte: 2}}},
            {$group: {_id: "$m", gb: {$sum: "$a"}}},
        ],
    },
    {
        name: "$addFields on the time field, then $match on it",
        pipeline: [
            {$addFields: {t: new Date(100)}},
            {$match: {t: {$gt: epoch}}},
            {$group: {_id: "$m", gb: {$max: "$t"}}},
        ],
    },
    {
        name: "$addFields on the meta field, then $match on it",
        pipeline: [
            {$addFields: {m: 5}},
            {$match: {m: {$gt: 3}}},
            {$group: {_id: "$m", gb: {$avg: "$a"}}},
        ],
    },
    {
        name: "meta filter + meta exclusion",
        pipeline: [{$match: {m: {$gt: metaObj}}}, {$project: {m: 0}}, {$count: "c"}],
    },
    {
        name: "dotted meta filter + meta exclusion",
        pipeline: [
            {$match: {"m.metaA": {$lte: 6}}},
            {$project: {m: 0}},
            {$group: {_id: "$a", gb: {$avg: "$t"}}},
        ],
    },
    {
        name: "time filter + measurement filter",
        pipeline: [
            {$match: {t: {$gt: epoch}, a: {$gt: 2}}},
            {$group: {_id: {a: "$a", m: "$m"}, gb: {$avg: "$t"}}},
        ],
    },
    {
        name: "measurement filter + time filter",
        pipeline: [
            {$match: {a: {$eq: 2}, t: {$lte: epoch}}},
            {$group: {_id: null, gb: {$bottomN: {n: 3, output: "$m", sortBy: {t: 1, _id: 1}}}}},
        ],
    },
    {
        name: "two time filters",
        pipeline: [
            {$match: {t: {$lte: epoch}}},
            {$match: {t: {$eq: epoch}}},
            {$group: {_id: "$m", gb: {$top: {output: "$a", sortBy: {t: 1, _id: 1}}}}},
        ],
    },
    {
        name: "computed meta projection + meta filter",
        pipeline: [{$project: {m: "$m"}}, {$match: {m: {$gt: metaObj}}}, {$count: "c"}],
    },
    {
        name: "computed meta projection + dotted meta filter",
        pipeline: [
            {$project: {m: "$m"}},
            {$match: {"m.metaA": {$lte: 6}}},
            {$group: {_id: "$m.metaB", gb: {$count: {}}}},
        ],
    },
    {
        name: "bucket-level $min of a measurement",
        pipeline: [
            {$match: {m: {$gt: metaObj}}},
            {$project: {m: 0}},
            {$group: {_id: null, gb: {$min: "$a"}}},
        ],
    },
    {
        name: "covered meta index scan",
        pipeline: [
            {$project: {m: "$m"}},
            {$match: {m: {$gt: metaObj}}},
            {$group: {_id: null, gb: {$min: "$m"}}},
        ],
    },
    {
        name: "bucket-level $count",
        pipeline: [{$project: {m: 0}}, {$project: {a: 0}}, {$count: "c"}],
    },
];

for (const {name, pipeline} of testCases) {
    // Keep the $sort out of the pushed-down plan so each case keeps the plan shape it targets.
    const fullPipeline = [...pipeline, {$_internalInhibitOptimization: {}}, {$sort: {_id: 1}}];
    assert.eq(
        regularColl.aggregate(fullPipeline).toArray(),
        tsColl.aggregate(fullPipeline).toArray(),
        `Got different results for '${name}'`,
        {pipeline},
    );
}
