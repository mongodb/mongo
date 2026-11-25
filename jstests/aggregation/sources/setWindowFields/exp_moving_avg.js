/**
 * Test that exponential moving average works as a window function.
 */
import {seedWithTickerData} from "jstests/aggregation/extras/window_function_helpers.js";

// TODO(SERVER-139291): Remove this multiversion check once 10.0 is last LTS.
const isMultiversion =
    Boolean(jsTest.options().useRandomBinVersionsWithinReplicaSet) ||
    Boolean(TestData.multiversionBinVersion);

const coll = db[jsTestName()];
coll.drop();

// Create a collection of tickers and prices.
const nDocsPerTicker = 10;
seedWithTickerData(coll, nDocsPerTicker);

const origDocs = coll.find().sort({_id: 1}).toArray();

// startIndex inclusive, endIndex exclusive.
function movingAvgForDocs(alpha) {
    let results = [];
    let lastVal = null;
    for (let i = 0; i < origDocs.length; i++) {
        if (!lastVal) {
            lastVal = origDocs[i].price;
        } else {
            lastVal = origDocs[i].price * alpha + lastVal * (1 - alpha);
        }
        results.push(lastVal);
    }
    return results;
}

// Test that $expMovingAvg returns null for windows which do not contain numeric values.
let results = coll
    .aggregate([
        {$addFields: {str: "hiya"}},
        {
            $setWindowFields: {
                sortBy: {_id: 1},
                output: {
                    expMovAvg: {$expMovingAvg: {input: "$str", N: 2}},
                },
            },
        },
    ])
    .toArray();
for (let index = 0; index < results.length; index++) {
    assert.eq(null, results[index].expMovAvg);
}
// Test simple case with N specified.
results = coll
    .aggregate([
        {
            $setWindowFields: {
                sortBy: {_id: 1},
                output: {
                    expMovAvg: {
                        $expMovingAvg: {input: "$price", N: 3},
                    },
                },
            },
        },
        // Working with NumberDecimals in JS is difficult. Compare doubles instead.
        {$addFields: {doubleVal: {$toDouble: "$expMovAvg"}}},
    ])
    .toArray();
const simpleNResult = movingAvgForDocs(2.0 / (3.0 + 1));

// Same test with manual alpha
for (let index = 0; index < results.length; index++) {
    assert.close(simpleNResult[index], results[index].doubleVal, "Disagreement at index " + index);
}

results = coll
    .aggregate([
        {
            $setWindowFields: {
                sortBy: {_id: 1},
                output: {
                    expMovAvg: {
                        $expMovingAvg: {input: "$price", alpha: 0.5},
                    },
                },
            },
        },
        // Working with NumberDecimals in JS is difficult. Compare doubles instead.
        {$addFields: {doubleVal: {$toDouble: "$expMovAvg"}}},
    ])
    .toArray();
const simpleAlphaResult = movingAvgForDocs(0.5);
for (let index = 0; index < results.length; index++) {
    assert.close(
        simpleAlphaResult[index],
        results[index].doubleVal,
        "Disagreement at index " + index,
    );
}

// Succeed with more interesting alpha.
results = coll
    .aggregate([
        {
            $setWindowFields: {
                sortBy: {_id: 1},
                output: {
                    expMovAvg: {
                        $expMovingAvg: {input: "$price", alpha: 0.279},
                    },
                },
            },
        },
        // Working with NumberDecimals in JS is difficult. Compare doubles instead.
        {$addFields: {doubleVal: {$toDouble: "$expMovAvg"}}},
    ])
    .toArray();
const complexAlphaResult = movingAvgForDocs(0.279);
for (let index = 0; index < results.length; index++) {
    assert.close(
        complexAlphaResult[index],
        results[index].doubleVal,
        "Disagreement at index " + index,
    );
}

// Fails if argument type or contents are incorrect.
assert.commandFailedWithCode(
    db.runCommand({
        aggregate: coll.getName(),
        pipeline: [
            {
                $setWindowFields: {
                    sortBy: {_id: 1},
                    output: {
                        expMovAvg: {
                            $expMovingAvg: {input: "$price", alpha: 0.5, N: 2},
                        },
                    },
                },
            },
        ],
        cursor: {},
    }),
    ErrorCodes.FailedToParse,
);
assert.commandFailedWithCode(
    db.runCommand({
        aggregate: coll.getName(),
        pipeline: [
            {
                $setWindowFields: {
                    sortBy: {_id: 1},
                    output: {
                        expMovAvg: {
                            $expMovingAvg: {input: "$price", N: 0.5},
                        },
                    },
                },
            },
        ],
        cursor: {},
    }),
    ErrorCodes.FailedToParse,
);
assert.commandFailedWithCode(
    db.runCommand({
        aggregate: coll.getName(),
        pipeline: [
            {
                $setWindowFields: {
                    sortBy: {_id: 1},
                    output: {
                        expMovAvg: {
                            $expMovingAvg: {input: "$price", N: "food"},
                        },
                    },
                },
            },
        ],
        cursor: {},
    }),
    ErrorCodes.FailedToParse,
);
assert.commandFailedWithCode(
    db.runCommand({
        aggregate: coll.getName(),
        pipeline: [
            {
                $setWindowFields: {
                    sortBy: {_id: 1},
                    output: {
                        expMovAvg: {
                            $expMovingAvg: {str: "$price", N: 2},
                        },
                    },
                },
            },
        ],
        cursor: {},
    }),
    ErrorCodes.FailedToParse,
);
assert.commandFailedWithCode(
    db.runCommand({
        aggregate: coll.getName(),
        pipeline: [
            {
                $setWindowFields: {
                    sortBy: {_id: 1},
                    output: {
                        expMovAvg: {
                            $expMovingAvg: {str: "$price", N: 2},
                            randomArg: 2,
                        },
                    },
                },
            },
        ],
        cursor: {},
    }),
    ErrorCodes.FailedToParse,
);
assert.commandFailedWithCode(
    db.runCommand({
        aggregate: coll.getName(),
        pipeline: [
            {
                $setWindowFields: {
                    sortBy: {_id: 1},
                    output: {
                        expMovAvg: {
                            $expMovingAvg: "$price",
                        },
                    },
                },
            },
        ],
        cursor: {},
    }),
    ErrorCodes.FailedToParse,
);

// Fails if an explicit 'sortBy' is not given.
assert.commandFailedWithCode(
    db.runCommand({
        aggregate: coll.getName(),
        pipeline: [
            {
                $setWindowFields: {
                    output: {
                        expMovAvg: {
                            $expMovingAvg: {input: "$price", N: 1},
                        },
                    },
                },
            },
        ],
        cursor: {},
    }),
    ErrorCodes.FailedToParse,
);

// Fails if 'alpha' is not between 0 and 1, exclusive.
assert.commandFailedWithCode(
    db.runCommand({
        aggregate: coll.getName(),
        pipeline: [
            {
                $setWindowFields: {
                    sortBy: {_id: 1},
                    output: {
                        expMovAvg: {
                            $expMovingAvg: {input: "$price", alpha: 1.0},
                        },
                    },
                },
            },
        ],
        cursor: {},
    }),
    ErrorCodes.FailedToParse,
);
assert.commandFailedWithCode(
    db.runCommand({
        aggregate: coll.getName(),
        pipeline: [
            {
                $setWindowFields: {
                    sortBy: {_id: 1},
                    output: {
                        expMovAvg: {
                            $expMovingAvg: {input: "$price", alpha: 0.0},
                        },
                    },
                },
            },
        ],
        cursor: {},
    }),
    ErrorCodes.FailedToParse,
);
assert.commandWorked(
    db.runCommand({
        aggregate: coll.getName(),
        pipeline: [
            {
                $setWindowFields: {
                    sortBy: {_id: 1},
                    output: {
                        expMovAvg: {
                            $expMovingAvg: {input: "$price", alpha: NumberDecimal("1.0E-1")},
                        },
                    },
                },
            },
        ],
        cursor: {},
    }),
);

// The output type of $expMovingAvg within a partition depends only on the inputs of that
// partition. Verify that a Decimal128 input in one partition does not change the output type of
// another partition that only has doubles.
if (!isMultiversion) {
    const typeColl = db[jsTestName() + "_types"];
    typeColl.drop();
    assert.commandWorked(
        typeColl.insert([
            {_id: 1, p: "a", t: 1, x: NumberDecimal("1")},
            {_id: 2, p: "b", t: 1, x: 2.0},
            {_id: 3, p: "b", t: 2, x: 4.0},
        ]),
    );

    function emaTypesByPartition(extraStages) {
        const res = typeColl
            .aggregate([
                ...extraStages,
                {
                    $setWindowFields: {
                        partitionBy: "$p",
                        sortBy: {t: 1, _id: 1},
                        output: {ema: {$expMovingAvg: {input: "$x", alpha: 0.5}}},
                    },
                },
                {$project: {_id: 1, p: 1, emaType: {$type: "$ema"}}},
                {$sort: {_id: 1}},
            ])
            .toArray();
        const types = {};
        for (const doc of res) {
            (types[doc.p] = types[doc.p] || []).push(doc.emaType);
        }
        return types;
    }

    // Partition "b" alone only sees doubles, so its results are doubles.
    assert.eq({b: ["double", "double"]}, emaTypesByPartition([{$match: {p: "b"}}]));

    // With both partitions, partition "a" yields a decimal and "b" is unaffected.
    const bothTypes = emaTypesByPartition([]);
    assert.eq(["decimal"], bothTypes.a, bothTypes);

    // Partition "b" only has double inputs, so its output type must not depend on the decimal
    // input in partition "a", regardless of the order in which the partitions are processed.
    assert.eq({a: ["decimal"], b: ["double", "double"]}, bothTypes);
    typeColl.drop();
}
