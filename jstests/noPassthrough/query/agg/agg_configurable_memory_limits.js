// Tests configurable aggregation memory limits and $indexOfArray lookup correctness.
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";

const conn = MongoRunner.runMongod();
assert.neq(null, conn, "mongod was unable to start up");
const db = conn.getDB("test");
const coll = db.agg_configurable_memory_limit;

// Function to change the parameter value and return the previous value.
function setParam(param, val) {
    const res = db.adminCommand({setParameter: 1, [param]: val});
    assert.commandWorked(res);
    return res.was;
}

// The approximate size of the strings below is 22-25 bytes, so configure one memory limit such that
// 100 of these strings will surely exceed it but 24 of them won't, and another such that 24 will
// exceed as well.
const stringSize = 22;
const nSetBaseline = 20;
const memLimitArray = (nSetBaseline * 5 * stringSize) / 2;
const memLimitSet = ((nSetBaseline + 4) * stringSize) / 2;

const bulk = coll.initializeUnorderedBulkOp();
for (let i = 0; i < nSetBaseline; i++) {
    bulk.insert({_id: 5 * i + 0, y: "string 0"});
    bulk.insert({_id: 5 * i + 1, y: "string 1"});
    bulk.insert({_id: 5 * i + 2, y: "string 2"});
    bulk.insert({_id: 5 * i + 3, y: "string 3"});
    bulk.insert({_id: 5 * i + 4, y: "string " + 5 * i + 4});
}
assert.commandWorked(bulk.execute());

(function testInternalQueryMaxPushBytesSetting() {
    // Test that the default 100MB memory limit isn't reached with our data.
    assert.doesNotThrow(() => coll.aggregate([{$group: {_id: null, strings: {$push: "$y"}}}]));

    // Now lower the limit to test that its configuration is obeyed.
    const originalVal = setParam("internalQueryMaxPushBytes", memLimitArray);
    assert.throwsWithCode(
        () => coll.aggregate([{$group: {_id: null, strings: {$push: "$y"}}}]),
        ErrorCodes.ExceededMemoryLimit,
    );
    setParam("internalQueryMaxPushBytes", originalVal);
})();

(function testInternalQueryMaxPushBytesSettingWindowFunc() {
    let pipeline = [{$setWindowFields: {sortBy: {_id: 1}, output: {v: {$push: "$y"}}}}];
    // Test that the default 100MB memory limit isn't reached with our data.
    assert.doesNotThrow(() => coll.aggregate(pipeline));

    // Now lower the limit to test that its configuration is obeyed.
    const originalVal = setParam("internalQueryMaxPushBytes", memLimitArray);
    assert.throwsWithCode(() => coll.aggregate(pipeline), ErrorCodes.ExceededMemoryLimit);
    setParam("internalQueryMaxPushBytes", originalVal);
})();

(function testInternalQueryMaxAddToSetBytesSetting() {
    // Test that the default 100MB memory limit isn't reached with our data.
    assert.doesNotThrow(() => coll.aggregate([{$group: {_id: null, strings: {$addToSet: "$y"}}}]));

    // Test that $addToSet needs a tighter limit than $push (because some of the strings are the
    // same).
    const originalVal = setParam("internalQueryMaxAddToSetBytes", memLimitArray);
    assert.doesNotThrow(() => coll.aggregate([{$group: {_id: null, strings: {$addToSet: "$y"}}}]));

    setParam("internalQueryMaxAddToSetBytes", memLimitSet);
    assert.throwsWithCode(
        () => coll.aggregate([{$group: {_id: null, strings: {$addToSet: "$y"}}}]),
        ErrorCodes.ExceededMemoryLimit,
    );
    setParam("internalQueryMaxAddToSetBytes", originalVal);
})();

(function testInternalQueryMaxAddToSetBytesSettingWindowFunc() {
    let pipeline = [{$setWindowFields: {sortBy: {_id: 1}, output: {v: {$addToSet: "$y"}}}}];
    // Test that the default 100MB memory limit isn't reached with our data.
    assert.doesNotThrow(() => coll.aggregate(pipeline));

    // Test that $addToSet needs a tighter limit than $concatArrays (because some of the strings are
    // the same).
    const originalVal = setParam("internalQueryMaxAddToSetBytes", memLimitArray);
    assert.doesNotThrow(() => coll.aggregate(pipeline));

    // Test that a tighter limit for $addToSet is obeyed.
    setParam("internalQueryMaxAddToSetBytes", memLimitSet);
    assert.throwsWithCode(() => coll.aggregate(pipeline), ErrorCodes.ExceededMemoryLimit);
    setParam("internalQueryMaxAddToSetBytes", originalVal);
})();

(function testInternalQueryTopNAccumulatorBytesSetting() {
    // Capture the default value of 'internalQueryTopNAccumulatorBytes' to reset in between runs.
    const res = assert.commandWorked(db.adminCommand({getParameter: 1, internalQueryTopNAccumulatorBytes: 1}));
    const topNDefault = res["internalQueryTopNAccumulatorBytes"];

    // Test that the 'n' family of accumulators behaves similarly.
    for (const op of ["$firstN", "$lastN", "$minN", "$maxN", "$topN", "$bottomN"]) {
        let spec = {n: 200};

        // $topN/$bottomN both require a sort specification.
        if (op === "$topN" || op === "$bottomN") {
            spec["sortBy"] = {y: 1};
            spec["output"] = "$y";
        } else {
            // $firstN/$lastN/$minN/$maxN accept 'input'.
            spec["input"] = "$y";
        }

        // First, verify that the accumulator doesn't throw.
        db.adminCommand({setParameter: 1, internalQueryTopNAccumulatorBytes: topNDefault});
        assert.doesNotThrow(() => coll.aggregate([{$group: {_id: null, strings: {[op]: spec}}}]));

        // Then, verify that the memory limit throws when lowered.
        db.adminCommand({setParameter: 1, internalQueryTopNAccumulatorBytes: 100});
        assert.throwsWithCode(
            () => coll.aggregate([{$group: {_id: null, strings: {[op]: spec}}}]),
            ErrorCodes.ExceededMemoryLimit,
        );
    }
})();

(function testInternalQueryMaxMapReduceExpressionBytesSetting() {
    const str = "a".repeat(100);
    const mapPipeline = [{$project: {a: {$map: {input: {$range: [0, 100]}, in: str}}}}];
    const reducePipeline = [
        {
            $project: {
                a: {$reduce: {input: {$range: [0, 100]}, initialValue: [], in: {$concatArrays: ["$$value", [str]]}}},
            },
        },
    ];

    // Test that the default 100MB memory limit isn't reached with our data.
    assert.doesNotThrow(() => coll.aggregate(mapPipeline));
    assert.doesNotThrow(() => coll.aggregate(reducePipeline));

    // Now lower the limit to test that its configuration is obeyed.
    assert.commandWorked(db.adminCommand({setParameter: 1, internalQueryMaxMapReduceExpressionBytes: memLimitArray}));
    assert.throwsWithCode(() => coll.aggregate(mapPipeline), ErrorCodes.ExceededMemoryLimit);
    assert.throwsWithCode(() => coll.aggregate(reducePipeline), ErrorCodes.ExceededMemoryLimit);
})();

(function testInternalQueryMaxRangeBytesSetting() {
    // Test that the default 100MB memory limit isn't reached with our data.
    assert.doesNotThrow(() => coll.aggregate([{$project: {a: {$range: [0, 100]}}}]));

    // Now lower the limit to test that its configuration is obeyed.
    assert.commandWorked(db.adminCommand({setParameter: 1, internalQueryMaxRangeBytes: memLimitArray}));
    assert.throwsWithCode(() => coll.aggregate([{$project: {a: {$range: [0, 100]}}}]), ErrorCodes.ExceededMemoryLimit);
})();

(function testInternalQueryMaxExpressionOutputBytesSetting() {
    const largeObject = {};
    const largeArrayOfArrays = [];
    for (let i = 0; i < 20; ++i) {
        // Add "$_id" to prevent constant folding
        const largeRange = {$range: [{$add: ["$_id", i * 10]}, {$add: ["$_id", (i + 1) * 10]}]};
        largeArrayOfArrays.push(largeRange);
        largeObject["field" + i] = largeRange;
    }

    const pipelines = [
        [{$project: {a: {$expr: largeObject}}}],
        [{$project: {a: largeArrayOfArrays}}],
        [{$project: {a: {$concatArrays: largeArrayOfArrays}}}],
        [{$project: {a: {$setUnion: largeArrayOfArrays}}}],
        [{$project: {a: {$zip: {inputs: largeArrayOfArrays}}}}],
    ];

    if (FeatureFlagUtil.isPresentAndEnabled(db, "ConvertBinDataVectors")) {
        pipelines.push([{$project: {a: {$convert: {input: HexData(9, "1000" + "ff".repeat(20)), to: "array"}}}}]);
    }

    for (const pipeline of pipelines) {
        assert.doesNotThrow(() => coll.aggregate(pipeline), [], tojson(pipeline));
    }

    assert.commandWorked(db.adminCommand({setParameter: 1, internalQueryMaxExpressionOutputBytes: memLimitArray}));

    for (const pipeline of pipelines) {
        assert.throwsWithCode(() => coll.aggregate(pipeline), ErrorCodes.ExceededMemoryLimit, [], tojson(pipeline));
    }
})();

(function testInternalQueryMaxMemoryIntensiveExpressions() {
    // Pipeline covering all 9 tracked memory-intensive expressions:
    //   $addFields stage: $range (1)
    //   $project stage:   $range (2), $map (3), $reduce (4), $concatArrays (5),
    //                     $setUnion (6), $zip (7), $array literal (8), $object literal (9)
    // The $addFields stage creates an array field so downstream expressions can reference it
    // via "$arr" instead of introducing extra tracked sub-expressions.
    // $array is triggered by the [1, 2, 3] literal inside $arrayElemAt's argument list.
    // $object is triggered by the {a: "$y"} literal passed as the $mergeObjects argument.
    const pipeline = [
        {$addFields: {arr: {$range: [0, 3]}}},
        {
            $project: {
                ranged: {$range: [0, 5]},
                mapped: {$map: {input: "$arr", as: "x", in: "$$x"}},
                reduced: {
                    $reduce: {input: "$arr", initialValue: 0, in: {$add: ["$$value", "$$this"]}},
                },
                concat: {$concatArrays: ["$arr", "$arr"]},
                union: {$setUnion: ["$arr", "$arr"]},
                zipped: {$zip: {inputs: ["$arr", "$arr"]}},
                firstOfArr: {$arrayElemAt: [[1, 2, 3], 0]},
                merged: {$mergeObjects: {a: "$y"}},
            },
        },
    ];

    // Verify the pipeline works at the default limit.
    assert.doesNotThrow(() => coll.aggregate(pipeline));

    // Set limit below expression count (9) to trigger the error at parse time.
    const originalVal = setParam("internalQueryMaxMemoryIntensiveExpressions", 8);
    assert.throwsWithCode(() => coll.aggregate(pipeline), 12876600);
    setParam("internalQueryMaxMemoryIntensiveExpressions", originalVal);
})();

(function testIndexOfArrayLookupHelper() {
    // This branch always builds a lookup helper for constant arrays; it has no tracker-based
    // budget or fallback. The $range that supplies the array still obeys its own memory limit.
    const rangeSize = 10000;
    const pipeline = [{$project: {idx: {$indexOfArray: [{$range: [0, rangeSize]}, "$_id"]}}}, {$sort: {_id: 1}}];
    const originalRangeLimit = setParam("internalQueryMaxRangeBytes", 100 * 1024 * 1024);
    try {
        assert.eq(
            Array.from({length: nSetBaseline * 5}, (_, i) => ({_id: i, idx: i})),
            coll.aggregate(pipeline).toArray(),
        );
        setParam("internalQueryMaxRangeBytes", 1024);
        assert.throwsWithCode(() => coll.aggregate(pipeline).toArray(), ErrorCodes.ExceededMemoryLimit);
    } finally {
        setParam("internalQueryMaxRangeBytes", originalRangeLimit);
    }

    // Keep the search value nonconstant so optimization builds the helper rather than folding
    // the entire expression. Compare constant-array lookup and document-array linear search
    // against explicit expected indexes, including duplicate matches and exclusive end bounds.
    const lookupColl = db.index_of_array_lookup;
    const array = [4, 2, 4, 1, 4];
    assert.commandWorked(
        lookupColl.insert([
            {_id: 0, array, search: 4, start: 0, end: 5, expected: 0},
            {_id: 1, array, search: 4, start: 1, end: 5, expected: 2},
            {_id: 2, array, search: 4, start: 3, end: 5, expected: 4},
            {_id: 3, array, search: 4, start: 1, end: 2, expected: -1},
            {_id: 4, array, search: 3, start: 0, end: 5, expected: -1},
            {_id: 5, array, search: 4, start: 5, end: 5, expected: -1},
        ]),
    );
    const results = lookupColl
        .aggregate([
            {
                $project: {
                    expected: 1,
                    indexed: {$indexOfArray: [{$literal: array}, "$search", "$start", "$end"]},
                    linear: {$indexOfArray: ["$array", "$search", "$start", "$end"]},
                },
            },
        ])
        .toArray();
    for (const result of results) {
        assert.eq(result.expected, result.indexed, tojson(result));
        assert.eq(result.expected, result.linear, tojson(result));
    }
})();
MongoRunner.stopMongod(conn);
