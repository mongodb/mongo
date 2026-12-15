/**
 * Tests that join optimization falls back gracefully in cases when it is not supported.
 * @tags: [
 *   requires_fcv_90,
 *   requires_sbe
 * ]
 */
import {
    joinOptUsed,
    plannerStageIsJoinOptNode,
    setNonArrayValidator,
} from "jstests/libs/query/join_utils.js";
import {
    getWinningPlanFromExplain,
    getAllPlanStages,
    getQueryPlanner,
} from "jstests/libs/query/analyze_plan.js";

let conn = MongoRunner.runMongod({
    setParameter: {
        featureFlagPathArrayness: true,
        featureFlagQueryTypeInference: true,
    },
});

const db1 = "test";
const db2 = "test2";
const db3 = "test3";
const configDb = "config";

const coll1 = conn.getDB(db1)[jsTestName() + "_coll1"];
const coll12 = conn.getDB(db1)[jsTestName() + "_coll2"];
const coll13 = conn.getDB(db1)[jsTestName() + "_coll3"];
const coll2 = conn.getDB(db2)[jsTestName() + "_coll2"];
const coll3 = conn.getDB(db3)[jsTestName() + "_coll3"];
const internalForeignCollPrefix = "cache.chunks." + db1 + "." + jsTestName();
const internalForeignColl2 = conn
    .getDB(configDb)
    .getCollection(internalForeignCollPrefix + "_coll2");
const internalForeignColl3 = conn
    .getDB(configDb)
    .getCollection(internalForeignCollPrefix + "_coll3");
const collBase = conn.getDB(db1)[jsTestName() + "_base"];
const collLeft = conn.getDB(db1)[jsTestName() + "_left"];
const collRight = conn.getDB(db1)[jsTestName() + "_right"];

coll1.drop();
coll12.drop();
coll13.drop();
coll2.drop();
coll3.drop();
internalForeignColl2.drop();
internalForeignColl3.drop();
collBase.drop();
collLeft.drop();
collRight.drop();

assert.commandWorked(coll1.insertOne({a: 1, b: 1, x: {c: 1}}));
assert.commandWorked(coll12.insertOne({a: 1, b: 1, c: 1, d: "foo"}));
assert.commandWorked(coll13.insertOne({a: 1, b: 1, d: "foo"}));
assert.commandWorked(coll2.insertOne({a: 1, b: 1}));
assert.commandWorked(coll3.insertOne({a: 1, b: 1}));
assert.commandWorked(internalForeignColl2.insertOne({a: 1, b: 1}));
assert.commandWorked(internalForeignColl3.insertOne({a: 1, b: 1}));
setNonArrayValidator(coll1, ["a", "b", "x.c"]);
setNonArrayValidator(coll12, ["a", "b", "c", "d"]);
setNonArrayValidator(coll13, ["a", "b", "d"]);
setNonArrayValidator(coll2, ["a", "b"]);
setNonArrayValidator(coll3, ["a", "b"]);
// The config internal database rejects collection validators, so these indexes remain the only
// supported way to provide path-arrayness metadata for these internal namespaces.
assert.commandWorked(internalForeignColl2.createIndex({dummy: 1, a: 1, b: 1}));
assert.commandWorked(internalForeignColl3.createIndex({dummy: 1, a: 1, b: 1}));
assert.commandWorked(collBase.insert({_id: 0, lk: 1, rk: 1}));
assert.commandWorked(collLeft.insert({_id: "left", lk: 1, a: 1}));
assert.commandWorked(collRight.insert({_id: "right", rk: 1, b: 1}));
assert.commandWorked(collBase.createIndex({lk: 1, rk: 1}));
assert.commandWorked(collLeft.createIndex({lk: 1}));
assert.commandWorked(collRight.createIndex({rk: 1}));

function assertSameResultsWithJoinOptToggled(coll, pipeline, aggOptions, expectedCount) {
    assert.commandWorked(
        conn.adminCommand({setParameter: 1, internalEnableJoinOptimization: false}),
    );
    assert.eq(coll.aggregate(pipeline, aggOptions).toArray().length, expectedCount);
    assert.commandWorked(
        conn.adminCommand({setParameter: 1, internalEnableJoinOptimization: true}),
    );
    assert.eq(coll.aggregate(pipeline, aggOptions).toArray().length, expectedCount);
}

function getFallbackReason(explain) {
    return getQueryPlanner(explain).joinOptimizer?.fallbackReason;
}

// This helper is for test cases where the entire pipeline is ineligible for join optimization.
function runTestCaseIneligiblePipeline({
    coll = coll1,
    pipeline,
    aggOptions = {},
    expectedCount,
    expectedFallbackReason,
}) {
    assertSameResultsWithJoinOptToggled(coll, pipeline, aggOptions, expectedCount);
    const explain = coll.explain().aggregate(pipeline, aggOptions);
    assert(
        !joinOptUsed(explain),
        "Expected join optimizer and actual usage differ: " + tojson(explain),
    );
    assert.eq(
        expectedFallbackReason,
        getFallbackReason(explain),
        "Unexpected join optimizer fallback reason",
        {explain},
    );
}

// This helper is for test cases where the prefix is eligible for join opt but the suffix is not
// eligible for join opt. We assert that join opt fell back gracefully by ensuring we observe
// only the expected number of join-opt nodes.
function runTestCaseIneligibleSuffix({
    coll = coll1,
    pipeline,
    aggOptions = {},
    expectedCount,
    expectedNumJoinNodes,
    expectedFallbackReason,
}) {
    assertSameResultsWithJoinOptToggled(coll, pipeline, aggOptions, expectedCount);
    const explain = coll.explain().aggregate(pipeline, aggOptions);

    // Since the prefix is join eligible we should see the usedJoinOptimization flag in the explain.
    assert(
        joinOptUsed(explain),
        "Expected join optimizer and actual usage differ: " + tojson(explain),
    );
    let stages = getAllPlanStages(getWinningPlanFromExplain(explain));
    const joinStages = stages.filter(plannerStageIsJoinOptNode);

    assert.eq(
        joinStages.length,
        expectedNumJoinNodes,
        "Unexpected number of join-opt nodes: " + tojson(explain),
    );

    assert.eq(
        expectedFallbackReason,
        getFallbackReason(explain),
        "Unexpected join optimizer fallback reason",
        {explain},
    );
}

// This helper is for test cases where the entire pipeline is eligible for join optimization.
function runTestCaseEligiblePipeline({
    coll = coll1,
    pipeline,
    aggOptions = {},
    expectedCount,
    expectedFallbackReason = null,
}) {
    assertSameResultsWithJoinOptToggled(coll, pipeline, aggOptions, expectedCount);
    const explain = coll.explain().aggregate(pipeline, aggOptions);
    assert(
        joinOptUsed(explain),
        "Expected join optimizer and actual usage differ: " + tojson(explain),
    );
    assert.eq(
        expectedFallbackReason,
        getFallbackReason(explain),
        "Unexpected join optimizer fallback reason",
        {explain},
    );
}

// Test empty pipeline. Fallback reason is undefined as explain contains no joinOptimizer section.
runTestCaseIneligiblePipeline({pipeline: [], expectedCount: 1, expectedFallbackReason: undefined});

// Cross-db $lookup is generally not supported, but config.cache.chunks.* is an internal exemption
// to the {from: {db: ..., coll: ...}} syntax. The join optimizer must still reject these pipelines
// because the foreign collections are in another database.
runTestCaseIneligiblePipeline({
    pipeline: [
        {
            $lookup: {
                from: {
                    db: configDb,
                    coll: internalForeignColl2.getName(),
                },
                localField: "a",
                foreignField: "a",
                as: "coll2",
            },
        },
        {$unwind: "$coll2"},
        {
            $lookup: {
                from: {
                    db: configDb,
                    coll: internalForeignColl3.getName(),
                },
                localField: "a",
                foreignField: "a",
                as: "coll3",
            },
        },
        {$unwind: "$coll3"},
    ],
    expectedCount: 1,
    // Note: we don't report a fallback reason on every query, only on those where we made progress in building a join model (and hence initialized query stats metrics). Server status updates for all fallbacks.
    expectedFallbackReason: null,
});

// Prefix is eligible but suffix is an internally-exempt cross-DB $lookup and therefore the whole
// pipeline is ineligible for join optimization.
runTestCaseIneligiblePipeline({
    pipeline: [
        {
            $lookup: {
                from: coll12.getName(),
                localField: "a",
                foreignField: "a",
                as: "coll12",
            },
        },
        {$unwind: "$coll12"},
        {
            $lookup: {
                from: {
                    db: configDb,
                    coll: internalForeignColl3.getName(),
                },
                localField: "a",
                foreignField: "a",
                as: "coll3",
            },
        },
        {$unwind: "$coll3"},
    ],
    expectedCount: 1,
    expectedFallbackReason: null,
});

// Query involving only a cross-product is not accepted by the join optimizer.
runTestCaseIneligiblePipeline({
    pipeline: [
        {
            $lookup: {
                from: coll2.getName(),
                pipeline: [{$match: {a: {$lt: 0}}}],
                as: "coll2",
            },
        },
        {$unwind: "$coll2"},
    ],
    expectedCount: 0,
    expectedFallbackReason: "graphDisconnected",
});

// Prefix eligible and suffix is cross-product $lookup is not accepted by the join optimizer.
runTestCaseIneligiblePipeline({
    pipeline: [
        {
            $lookup: {
                from: coll12.getName(),
                localField: "a",
                foreignField: "a",
                as: "coll12",
            },
        },
        {$unwind: "$coll12"},
        {
            $lookup: {
                from: coll13.getName(),
                pipeline: [{$match: {a: {$gt: 0}}}],
                as: "coll13",
            },
        },
        {$unwind: "$coll13"},
    ],
    expectedCount: 1,
    expectedFallbackReason: "graphDisconnected",
});

// Fallback if the prefix of the pipeline contains a $sort.
runTestCaseIneligiblePipeline({
    pipeline: [
        {$sort: {a: 1}},
        {$lookup: {from: coll12.getName(), as: "x", localField: "a", foreignField: "a"}},
        {$unwind: "$x"},
    ],
    expectedCount: 1,
    expectedFallbackReason: "ineligiblePrefixStage",
});

runTestCaseIneligiblePipeline({
    pipeline: [
        {$match: {b: 1}},
        {$sort: {a: 1}},
        {$lookup: {from: coll12.getName(), as: "x", localField: "a", foreignField: "a"}},
        {$unwind: "$x"},
    ],
    expectedCount: 1,
    expectedFallbackReason: "ineligiblePrefixStage",
});

// Fallback if the prefix of the pipeline contains an exclusion $project on the base collection.
runTestCaseIneligiblePipeline({
    pipeline: [
        {$project: {b: 0}},
        {$lookup: {from: coll12.getName(), as: "x", localField: "a", foreignField: "a"}},
        {$unwind: "$x"},
    ],
    expectedCount: 1,
    expectedFallbackReason: "ineligiblePrefixStage",
});

// Same, for an exclusion $project on a subpath, and with a preceding $match.
runTestCaseIneligiblePipeline({
    pipeline: [
        {$match: {b: 1}},
        {$project: {"x.c": 0}},
        {$lookup: {from: coll12.getName(), as: "x", localField: "a", foreignField: "a"}},
        {$unwind: "$x"},
    ],
    expectedCount: 1,
    expectedFallbackReason: "ineligiblePrefixStage",
});

// Excluding only "_id" is still an exclusion projection, so it falls back too.
runTestCaseIneligiblePipeline({
    pipeline: [
        {$project: {_id: 0}},
        {$lookup: {from: coll12.getName(), as: "x", localField: "a", foreignField: "a"}},
        {$unwind: "$x"},
    ],
    expectedCount: 1,
    expectedFallbackReason: "ineligiblePrefixStage",
});

// Excluding "_id" while including other fields is fine.
runTestCaseEligiblePipeline({
    pipeline: [
        {$project: {_id: 0, m: "$a"}},
        {$lookup: {from: coll12.getName(), as: "x", localField: "m", foreignField: "a"}},
        {$unwind: "$x"},
    ],
    expectedCount: 1,
});

// An exclusion $project is only restricted on the base collection- it is still supported inside a
// $lookup sub-pipeline.
runTestCaseEligiblePipeline({
    pipeline: [
        {
            $lookup: {
                from: coll12.getName(),
                as: "x",
                localField: "a",
                foreignField: "a",
                pipeline: [{$project: {d: 0}}],
            },
        },
        {$unwind: "$x"},
    ],
    expectedCount: 1,
});

// An exclusion $project after the joins (in the suffix) is unaffected.
runTestCaseEligiblePipeline({
    pipeline: [
        {$lookup: {from: coll12.getName(), as: "x", localField: "a", foreignField: "a"}},
        {$unwind: "$x"},
        {$project: {"x._id": 0}},
    ],
    expectedCount: 1,
    // The prefix is join-optimized, but the exclusion $project in the suffix stops the join graph,
    // so a fallback reason is still reported.
    expectedFallbackReason: "unsupportedStage",
});

// Fallback if $lookup sub-pipeline contains a $sort.
runTestCaseIneligiblePipeline({
    pipeline: [
        {
            $lookup: {
                from: coll12.getName(),
                as: "x",
                localField: "a",
                foreignField: "a",
                pipeline: [{$sort: {a: 1}}],
            },
        },
        {$unwind: "$x"},
    ],
    expectedCount: 1,
    expectedFallbackReason: "ineligibleSubPipelineStage",
});

// Regression test for tassert 11116400 "unexpected $match": a $limit before a $match prevents the
// $match from being folded into the base collection's CanonicalQuery (it must run after the limit).
// The $limit is still pushed down, leaving the $match as the first stage seen by the join-building
// loop before any $lookup is absorbed. The optimizer must fall back gracefully rather than trip the
// tripwire assertion.
runTestCaseIneligiblePipeline({
    pipeline: [
        {$limit: 1},
        {$match: {a: 1}},
        {$lookup: {from: coll12.getName(), as: "x", localField: "a", foreignField: "a"}},
        {$unwind: "$x"},
    ],
    expectedCount: 1,
    expectedFallbackReason: "ineligiblePrefixStage",
});

// Join opt should be applied to the prefix because it is eligible but
// *not* the remaining pipeline because of the $sort in the suffix.
runTestCaseIneligibleSuffix({
    pipeline: [
        {
            $lookup: {
                from: coll12.getName(),
                localField: "a",
                foreignField: "a",
                as: "coll12",
            },
        },
        {$unwind: "$coll12"},
        {$sort: {a: -1}},
        {
            $lookup: {
                from: coll13.getName(),
                pipeline: [{$match: {a: {$gt: 0}}}],
                localField: "b",
                foreignField: "b",
                as: "coll13",
            },
        },
        {$unwind: "$coll13"},
    ],
    expectedCount: 1,
    expectedNumJoinNodes: 1,
    expectedFallbackReason: "unsupportedStage",
});

// Conflicting prefix in the second as field
runTestCaseIneligibleSuffix({
    pipeline: [
        {$lookup: {from: coll12.getName(), as: "x.y", localField: "x.c", foreignField: "c"}},
        {$unwind: "$x.y"},
        {$lookup: {from: coll13.getName(), as: "x.y.z", localField: "x.y.d", foreignField: "d"}},
        {$unwind: "$x.y.z"},
    ],
    expectedCount: 1,
    expectedNumJoinNodes: 1,
    expectedFallbackReason: "invalidEmbedPath",
});

// Conflicting prefix in the second as field.
runTestCaseIneligibleSuffix({
    pipeline: [
        {$lookup: {from: coll12.getName(), as: "x.y.z", localField: "x.c", foreignField: "c"}},
        {$unwind: "$x.y.z"},
        {$lookup: {from: coll13.getName(), as: "x.y", localField: "x.y.z.d", foreignField: "d"}},
        {$unwind: "$x.y"},
    ],
    expectedCount: 1,
    expectedNumJoinNodes: 1,
    expectedFallbackReason: "invalidEmbedPath",
});

// Conflicting prefix in the second as field.
runTestCaseIneligibleSuffix({
    pipeline: [
        {$lookup: {from: coll12.getName(), as: "x", localField: "x.c", foreignField: "c"}},
        {$unwind: "$x"},
        {$lookup: {from: coll13.getName(), as: "x.y", localField: "b", foreignField: "a"}},
        {$unwind: "$x.y"},
    ],
    expectedCount: 1,
    expectedNumJoinNodes: 1,
    expectedFallbackReason: "invalidEmbedPath",
});

// Conflicting prefix in the second as field.
runTestCaseIneligibleSuffix({
    pipeline: [
        {$lookup: {from: coll12.getName(), as: "x.y", localField: "x.c", foreignField: "c"}},
        {$unwind: "$x.y"},
        {$lookup: {from: coll13.getName(), as: "x", localField: "b", foreignField: "a"}},
        {$unwind: "$x"},
    ],
    expectedCount: 1,
    expectedNumJoinNodes: 1,
    expectedFallbackReason: "invalidEmbedPath",
});

runTestCaseEligiblePipeline({
    pipeline: [
        {$lookup: {from: coll12.getName(), as: "x.y", localField: "x.c", foreignField: "c"}},
        {$unwind: "$x.y"},
        {$lookup: {from: coll13.getName(), as: "x.z", localField: "b", foreignField: "a"}},
        {$unwind: "$x.z"},
    ],
    expectedCount: 1,
});

// The second lookup's "as" field shadows the first lookup's localField. Embedding the second
// lookup's result at "x" overwrites "x.c", which the first lookup reads as its localField. The two
// joins are not commutable, so the second lookup must stay in the suffix: otherwise a reordered
// plan would evaluate "x.c = c" against the overwritten value and drop the matching document.
runTestCaseIneligibleSuffix({
    pipeline: [
        {$lookup: {from: coll12.getName(), as: "matched", localField: "x.c", foreignField: "c"}},
        {$unwind: "$matched"},
        {$lookup: {from: coll13.getName(), as: "x", localField: "b", foreignField: "b"}},
        {$unwind: "$x"},
    ],
    expectedCount: 1,
    expectedNumJoinNodes: 1,
    expectedFallbackReason: "invalidEmbedPath",
});

// $lookup with no join predicate can still be optimized if the rest of the pipeline establishes
// a connected join graph.
runTestCaseEligiblePipeline({
    pipeline: [
        {
            $lookup: {
                from: coll12.getName(),
                as: "coll12",
                pipeline: [],
            },
        },
        {$unwind: "$coll12"},
        {
            $lookup: {
                from: coll13.getName(),
                let: {a: "$a", a12: "$coll12.a"},
                pipeline: [
                    {$match: {$expr: {$and: [{$eq: ["$a", "$$a"]}, {$eq: ["$a", "$$a12"]}]}}},
                ],
                as: "coll13",
            },
        },
        {$unwind: "$coll13"},
    ],
    expectedCount: 1,
});

// Eligible prefix followed by ineligible $unwind with preserveNullAndEmptyArrays.
runTestCaseIneligibleSuffix({
    pipeline: [
        {$lookup: {from: coll12.getName(), as: "coll12", localField: "a", foreignField: "a"}},
        {$unwind: "$coll12"},
        {$lookup: {from: coll13.getName(), as: "coll13", localField: "b", foreignField: "b"}},
        {$unwind: {path: "$coll13", preserveNullAndEmptyArrays: true}},
    ],
    expectedCount: 1,
    expectedNumJoinNodes: 1,
    expectedFallbackReason: "outerJoinUnwind",
});

// Eligible prefix followed by ineligible $unwind with includeArrayIndex.
runTestCaseIneligibleSuffix({
    pipeline: [
        {$lookup: {from: coll12.getName(), as: "coll12", localField: "a", foreignField: "a"}},
        {$unwind: "$coll12"},
        {$lookup: {from: coll13.getName(), as: "coll13", localField: "b", foreignField: "b"}},
        {$unwind: {path: "$coll13", includeArrayIndex: "idx"}},
    ],
    expectedCount: 1,
    expectedNumJoinNodes: 1,
    expectedFallbackReason: "unwindIncludeArrayIndex",
});

// Fallback when $unwind has both preserveNullAndEmptyArrays and includeArrayIndex.
runTestCaseIneligiblePipeline({
    pipeline: [
        {$lookup: {from: coll12.getName(), as: "x", localField: "a", foreignField: "a"}},
        {$unwind: {path: "$x", preserveNullAndEmptyArrays: true, includeArrayIndex: "idx"}},
    ],
    expectedCount: 1,
    expectedFallbackReason: "outerJoinUnwind",
});

// Aggregation is ineligible when a hint is specified.
assert.commandWorked(coll1.createIndex({a: 1}));
assert.commandWorked(coll12.createIndex({a: 1}));

runTestCaseIneligiblePipeline({
    pipeline: [
        {
            $lookup: {
                from: coll12.getName(),
                localField: "a",
                foreignField: "a",
                as: "coll12",
            },
        },
        {$unwind: "$coll12"},
    ],
    aggOptions: {hint: "a_1"},
    expectedCount: 1,
    expectedFallbackReason: null,
});

runTestCaseIneligiblePipeline({
    pipeline: [
        {
            $lookup: {
                from: coll12.getName(),
                localField: "a",
                foreignField: "a",
                as: "coll12",
            },
        },
        {$unwind: "$coll12"},
    ],
    aggOptions: {hint: {$natural: 1}},
    expectedCount: 1,
    expectedFallbackReason: null,
});

runTestCaseEligiblePipeline({
    pipeline: [
        {
            $lookup: {
                from: coll12.getName(),
                localField: "a",
                foreignField: "a",
                as: "coll12",
            },
        },
        {$unwind: "$coll12"},
    ],
    aggOptions: {hint: {}},
    expectedCount: 1,
});

// Rooted $ors on the base collection disqualify the query completely.
runTestCaseIneligiblePipeline({
    pipeline: [
        {$match: {$or: [{a: 1}, {a: 2}, {a: {$gt: 12}}]}},
        {
            $lookup: {
                from: coll12.getName(),
                localField: "a",
                foreignField: "a",
                as: "coll12",
            },
        },
        {$unwind: "$coll12"},
    ],
    expectedCount: 1,
    expectedFallbackReason: "rootedOrSubplanning",
});

// Same goes for a rooted $or on the first collection we're joining on.
runTestCaseIneligiblePipeline({
    pipeline: [
        {
            $lookup: {
                from: coll12.getName(),
                localField: "a",
                foreignField: "a",
                as: "coll12",
                pipeline: [{$match: {$or: [{a: 1}, {a: 2}, {a: {$gt: 12}}]}}],
            },
        },
        {$unwind: "$coll12"},
    ],
    expectedCount: 1,
    expectedFallbackReason: "rootedOrSubplanning",
});

// But, we will permit a prefix to a rooted-$or query.
runTestCaseIneligibleSuffix({
    pipeline: [
        {
            $lookup: {
                from: coll12.getName(),
                localField: "a",
                foreignField: "a",
                as: "coll12",
            },
        },
        {$unwind: "$coll12"},
        {
            $lookup: {
                from: coll13.getName(),
                let: {
                    "a": "$a",
                },
                pipeline: [
                    {$match: {$or: [{a: 1}, {a: 2}, {a: {$gt: 12}}], $expr: {$eq: ["$$a", "$a"]}}},
                ],
                as: "coll13",
            },
        },
        {$unwind: "$coll13"},
    ],
    expectedCount: 1,
    expectedNumJoinNodes: 1,
    expectedFallbackReason: "rootedOrSubplanning",
});

// We don't bail out if our predicate is too complex to run as a rooted-$or.
runTestCaseIneligibleSuffix({
    pipeline: [
        {
            $lookup: {
                from: coll12.getName(),
                localField: "a",
                foreignField: "a",
                as: "coll12",
            },
        },
        {$unwind: "$coll12"},
        {
            $lookup: {
                from: coll13.getName(),
                let: {
                    "a": "$a",
                },
                pipeline: [
                    {
                        $match: {
                            $or: [{a: 1}, {a: 2}, {a: {$gt: 12}}],
                            $expr: {$eq: ["$$a", "$a"]},
                            d: "foo",
                        },
                    },
                ],
                as: "coll13",
            },
        },
        {$unwind: "$coll13"},
    ],
    expectedCount: 1,
    expectedNumJoinNodes: 2,
    expectedFallbackReason: null,
});

// We don't support computed join predicates.
runTestCaseIneligiblePipeline({
    pipeline: [
        {
            $lookup: {
                from: coll12.getName(),
                as: "x",
                let: {aa: "$a"},
                pipeline: [
                    {$project: {a: "xyz-computed"}},
                    {$match: {$expr: {$eq: ["$a", "$$aa"]}}},
                ],
            },
        },
        {$unwind: "$x"},
    ],
    expectedCount: 0,
    expectedFallbackReason: "unsupportedStage",
});

runTestCaseIneligiblePipeline({
    pipeline: [
        {$project: {a: "some-computed-field"}},
        {$lookup: {from: coll12.getName(), as: "x", localField: "a", foreignField: "a"}},
        {$unwind: "$x"},
    ],
    expectedCount: 0,
    expectedFallbackReason: "unresolvableJoinPath",
});

// Numeric path in join predicate falls back gracefully even when the path is indexed.
// An index on "a.0" is not multikey (numeric components always address a single array element),
// but the join optimizer must still fall back because numeric paths are ineligible predicates.
{
    const collNumeric = conn.getDB(db1)[jsTestName() + "_numeric"];
    collNumeric.drop();
    assert.commandWorked(collNumeric.insertOne({a: [1, 2], b: 1}));

    // Index on "a.0": valid and not multikey because "a.0" always returns a single element.
    assert.commandWorked(collNumeric.createIndex({"a.0": 1}));

    // localField/foreignField syntax: a.0 (numeric) = a.
    runTestCaseIneligiblePipeline({
        pipeline: [
            {
                $lookup: {
                    from: collNumeric.getName(),
                    localField: "a",
                    foreignField: "a.0",
                    as: "joined",
                },
            },
            {$unwind: "$joined"},
        ],
        expectedCount: 1,
        expectedFallbackReason: "predicateFieldNumericComponent",
    });

    // $expr syntax.
    runTestCaseIneligiblePipeline({
        pipeline: [
            {
                $lookup: {
                    from: collNumeric.getName(),
                    let: {aa: "$a"},
                    pipeline: [{$match: {$expr: {$eq: ["$$aa", "$a.0"]}}}],
                    as: "joined",
                },
            },
            {$unwind: "$joined"},
        ],
        expectedCount: 1,
        expectedFallbackReason: "predicateFieldNumericComponent",
    });

    // Repeat, but now changing the base coll to be numeric.
    runTestCaseIneligiblePipeline({
        coll: collNumeric,
        pipeline: [
            {$lookup: {from: coll1.getName(), localField: "a.0", foreignField: "a", as: "joined"}},
            {$unwind: "$joined"},
        ],
        expectedCount: 1,
        expectedFallbackReason: "predicateFieldNumericComponent",
    });

    runTestCaseIneligiblePipeline({
        coll: collNumeric,
        pipeline: [
            {
                $lookup: {
                    from: coll1.getName(),
                    let: {aa: "$a.0"},
                    pipeline: [{$match: {$expr: {$eq: ["$$aa", "$a"]}}}],
                    as: "joined",
                },
            },
            {$unwind: "$joined"},
        ],
        expectedCount: 0,
        expectedFallbackReason: "predicateFieldNumericComponent",
    });

    // Validate trailing $match case.
    runTestCaseIneligiblePipeline({
        pipeline: [
            {
                $lookup: {
                    from: collNumeric.getName(),
                    pipeline: [],
                    as: "joined",
                },
            },
            {$unwind: "$joined"},
            {$match: {$expr: {$eq: ["$joined.a.0", "$a"]}}},
        ],
        expectedCount: 0,
        expectedFallbackReason: "graphDisconnected",
    });

    runTestCaseIneligiblePipeline({
        coll: collNumeric,
        pipeline: [
            {
                $lookup: {
                    from: coll1.getName(),
                    pipeline: [],
                    as: "joined",
                },
            },
            {$unwind: "$joined"},
            {$match: {$expr: {$eq: ["$joined.a", "$a.0"]}}},
        ],
        expectedCount: 0,
        expectedFallbackReason: "graphDisconnected",
    });
}

// Verifies the pipeline produces stable results with join opt toggled and that join opt is engaged.
function assertResultsStableAndJoinOptUsed(pipeline, expected) {
    assert.commandWorked(
        conn.adminCommand({setParameter: 1, internalEnableJoinOptimization: false}),
    );
    assert.sameMembers(expected, collBase.aggregate(pipeline).toArray());
    assert.commandWorked(
        conn.adminCommand({setParameter: 1, internalEnableJoinOptimization: true}),
    );
    assert.sameMembers(expected, collBase.aggregate(pipeline).toArray());
    const explain = collBase.explain().aggregate(pipeline);
    assert(joinOptUsed(explain), "Expected join optimization to be used", {explain});
}

// Verifies that join optimization handles system reference variables ($$NOW, $$ROOT, $$CURRENT)
// used in a $match comparison after a join.
for (const systemVar of ["$$NOW", "$$ROOT", "$$CURRENT"]) {
    assertResultsStableAndJoinOptUsed(
        [
            {$lookup: {from: collLeft.getName(), localField: "lk", foreignField: "lk", as: "left"}},
            {$unwind: "$left"},
            {
                $lookup: {
                    from: collRight.getName(),
                    localField: "rk",
                    foreignField: "rk",
                    as: "right",
                },
            },
            {$unwind: "$right"},
            {$match: {$expr: {$eq: [systemVar, "$left.a"]}}},
        ],
        [],
    );
}

// $$NOW.x: $$NOW is a Date so $$NOW.x is always missing; the $match matches nothing.
assertResultsStableAndJoinOptUsed(
    [
        {$lookup: {from: collLeft.getName(), localField: "lk", foreignField: "lk", as: "left"}},
        {$unwind: "$left"},
        {$lookup: {from: collRight.getName(), localField: "rk", foreignField: "rk", as: "right"}},
        {$unwind: "$right"},
        {$match: {$expr: {$eq: ["$$NOW.x", "$left.a"]}}},
    ],
    [],
);

// A $lookup subpipeline whose only predicate is a system variable reference has no extractable
// join predicate, so it is treated as a cross-product and the pipeline is ineligible for join opt.
for (const systemVar of ["$$NOW", "$$ROOT", "$$CURRENT"]) {
    runTestCaseIneligiblePipeline({
        coll: collBase,
        pipeline: [
            {
                $lookup: {
                    from: collLeft.getName(),
                    pipeline: [{$match: {$expr: {$eq: [systemVar, "$a"]}}}],
                    as: "left",
                },
            },
            {$unwind: "$left"},
        ],
        expectedCount: 0,
        expectedFallbackReason: "graphDisconnected",
    });
}

// A $lookup subpipeline that mixes a valid let-bound join predicate with a system variable
// reference: the system variable is treated as a residual filter and join optimization is still
// engaged for the valid predicate.
for (const systemVar of ["$$NOW", "$$ROOT", "$$CURRENT"]) {
    assertResultsStableAndJoinOptUsed(
        [
            {$lookup: {from: collLeft.getName(), localField: "lk", foreignField: "lk", as: "left"}},
            {$unwind: "$left"},
            {
                $lookup: {
                    from: collRight.getName(),
                    let: {rk: "$rk"},
                    pipeline: [
                        {
                            $match: {
                                $expr: {$and: [{$eq: ["$$rk", "$rk"]}, {$eq: [systemVar, "$b"]}]},
                            },
                        },
                    ],
                    as: "right",
                },
            },
            {$unwind: "$right"},
        ],
        [],
    );
}

// $$NOW.x in a $lookup subpipeline alongside a valid join predicate: also treated as residual.
assertResultsStableAndJoinOptUsed(
    [
        {$lookup: {from: collLeft.getName(), localField: "lk", foreignField: "lk", as: "left"}},
        {$unwind: "$left"},
        {
            $lookup: {
                from: collRight.getName(),
                let: {rk: "$rk"},
                pipeline: [
                    {$match: {$expr: {$and: [{$eq: ["$$rk", "$rk"]}, {$eq: ["$$NOW.x", "$b"]}]}}},
                ],
                as: "right",
            },
        },
        {$unwind: "$right"},
    ],
    [],
);

// Every join node is lowered to SBE, so a $match that SBE cannot execute must end the join prefix
// instead of being pushed into a join node.
{
    const collArr = conn.getDB(db1)[jsTestName() + "_arr"];
    collArr.drop();
    assert.commandWorked(collArr.insertOne({_id: 0, a: 1, arr: [1, 2]}));
    assert.commandWorked(collArr.createIndex({a: 1}));
    const lookupColl12 = {
        $lookup: {from: coll12.getName(), localField: "a", foreignField: "a", as: "c12"},
    };

    // Unsupported expression before the first $lookup.
    runTestCaseIneligiblePipeline({
        pipeline: [
            {$match: {$expr: {$eq: [{$getField: "a"}, 1]}}},
            lookupColl12,
            {$unwind: "$c12"},
        ],
        expectedCount: 1,
        expectedFallbackReason: "sbeIncompatibleExpression",
    });

    // Unsupported match expression inside the $lookup sub-pipeline.
    runTestCaseIneligiblePipeline({
        pipeline: [
            {
                $lookup: {
                    from: coll12.getName(),
                    localField: "a",
                    foreignField: "a",
                    pipeline: [{$match: {$jsonSchema: {properties: {d: {bsonType: "string"}}}}}],
                    as: "c12",
                },
            },
            {$unwind: "$c12"},
        ],
        expectedCount: 1,
        expectedFallbackReason: "sbeIncompatibleExpression",
    });

    // Numeric path component before the first $lookup.
    runTestCaseIneligiblePipeline({
        coll: collArr,
        pipeline: [{$match: {"arr.0": 1}}, lookupColl12, {$unwind: "$c12"}],
        expectedCount: 1,
        expectedFallbackReason: "sbeIncompatibleExpression",
    });

    // Numeric path component in the $match absorbed into $lookup+$unwind.
    runTestCaseIneligiblePipeline({
        pipeline: [
            {$lookup: {from: collArr.getName(), localField: "a", foreignField: "a", as: "f"}},
            {$unwind: "$f"},
            {$match: {"f.arr.0": 1}},
        ],
        expectedCount: 1,
        expectedFallbackReason: "sbeIncompatibleExpression",
    });

    // A numeric path component in the second $lookup only ends the prefix there.
    runTestCaseIneligibleSuffix({
        pipeline: [
            lookupColl12,
            {$unwind: "$c12"},
            {
                $lookup: {
                    from: collArr.getName(),
                    localField: "a",
                    foreignField: "a",
                    pipeline: [{$match: {"arr.0": 1}}],
                    as: "f",
                },
            },
            {$unwind: "$f"},
        ],
        expectedCount: 1,
        expectedNumJoinNodes: 1,
        expectedFallbackReason: "sbeIncompatibleExpression",
    });
}

// Hashed/wildcard/collated/partial indices fall back.
{
    for (const [baseIndexArgs, eligible] of [
        [[{a: 1}], true],
        // Note that numeric queries can use collated indices even if the query does not have one.
        [[{a: 1}, {collation: {locale: "en", strength: 2}}], false],
        [[{a: "hashed"}], false],
        [[{"$**": 1}], false],
        // Note that this partial index does satisfy the $match on the base collection.
        [[{a: 1}, {partialFilterExpression: {a: 42}}], false],
    ]) {
        const baseColl = conn.getDB(db1)[jsTestName() + "_hw_left"];
        baseColl.drop();
        assert.commandWorked(
            baseColl.insertMany(Array.from({length: 10}, (_, i) => ({_id: i, a: 0}))),
        );
        assert.commandWorked(baseColl.createIndex(...baseIndexArgs));
        // This supplies arrayness data for `a` without competing for the base access path.
        assert.commandWorked(baseColl.createIndex({b: 1, a: 1}));

        const runner = eligible ? runTestCaseEligiblePipeline : runTestCaseIneligiblePipeline;
        const reason = eligible ? null : "failedToGetSingleTableAccessViaCBR";

        runner({
            coll: baseColl,
            pipeline: [
                // The $match being selective keeps a collscan from being used.
                {$match: {a: 42}},
                {
                    $lookup: {
                        from: collRight.getName(),
                        localField: "a",
                        foreignField: "rk",
                        as: "test",
                    },
                },
                {$unwind: "$test"},
            ],
            expectedCount: 0,
            expectedFallbackReason: reason,
        });
    }
}

{
    const baseColl = conn.getDB(db1)[jsTestName() + "_mk_left"];
    baseColl.drop();
    assert.commandWorked(
        baseColl.insertMany(Array.from({length: 10}, (_, i) => ({_id: i, a: [i, 1000 + i], b: i}))),
    );
    assert.commandWorked(baseColl.createIndex({a: 1}));
    assert.commandWorked(baseColl.createIndex({b: 1, a: 1}));

    runTestCaseIneligiblePipeline({
        coll: baseColl,
        pipeline: [
            {$match: {a: 2000}},
            {
                $lookup: {
                    from: collRight.getName(),
                    localField: "b",
                    foreignField: "rk",
                    as: "test",
                },
            },
            {$unwind: "$test"},
        ],
        expectedCount: 0,
        expectedFallbackReason: "failedToGetSingleTableAccessViaCBR",
    });
}

// SBE cannot produce document metadata, such as the sort key that $rank needs, so a join node that
// depends on it must fall back.
{
    const lookupColl12 = {
        $lookup: {from: coll12.getName(), localField: "a", foreignField: "a", as: "c12"},
    };

    // Run the join prefix on its own first, so that a join plan cached for it is not reused below.
    runTestCaseEligiblePipeline({pipeline: [lookupColl12, {$unwind: "$c12"}], expectedCount: 1});

    // Window functions that depend on the sort key.
    for (const windowFunction of ["$rank", "$denseRank", "$documentNumber"]) {
        runTestCaseIneligiblePipeline({
            pipeline: [
                lookupColl12,
                {$unwind: "$c12"},
                {$setWindowFields: {sortBy: {_id: 1}, output: {r: {[windowFunction]: {}}}}},
            ],
            expectedCount: 1,
            expectedFallbackReason: "sbeIncompatibleExpression",
        });
    }

    // Other metadata after the join.
    runTestCaseIneligiblePipeline({
        pipeline: [lookupColl12, {$unwind: "$c12"}, {$addFields: {r: {$meta: "recordId"}}}],
        expectedCount: 1,
        expectedFallbackReason: "sbeIncompatibleExpression",
    });

    // A window function that does not depend on the sort key keeps the join prefix optimized.
    runTestCaseIneligibleSuffix({
        pipeline: [
            lookupColl12,
            {$unwind: "$c12"},
            {$setWindowFields: {sortBy: {_id: 1}, output: {r: {$shift: {output: "$b", by: 1}}}}},
        ],
        expectedCount: 1,
        expectedNumJoinNodes: 1,
        expectedFallbackReason: "unsupportedStage",
    });

    // $setWindowFields inside the $lookup sub-pipeline.
    runTestCaseIneligiblePipeline({
        pipeline: [
            {
                $lookup: {
                    from: coll12.getName(),
                    localField: "a",
                    foreignField: "a",
                    pipeline: [{$setWindowFields: {sortBy: {_id: 1}, output: {r: {$rank: {}}}}}],
                    as: "c12",
                },
            },
            {$unwind: "$c12"},
        ],
        expectedCount: 1,
        expectedFallbackReason: "ineligibleSubPipelineStage",
    });

    // Metadata inside the $lookup sub-pipeline.
    runTestCaseIneligiblePipeline({
        pipeline: [
            {
                $lookup: {
                    from: coll12.getName(),
                    localField: "a",
                    foreignField: "a",
                    pipeline: [{$addFields: {r: {$meta: "recordId"}}}],
                    as: "c12",
                },
            },
            {$unwind: "$c12"},
        ],
        expectedCount: 1,
        expectedFallbackReason: "sbeIncompatibleExpression",
    });
}

MongoRunner.stopMongod(conn);
