/**
 * Runs explain on join queries with single table predicates to ensure the memory of the new filters
 * created by JOO's STP propagation logic is held onto for the whole lifetime of the query.
 * Also verifies that an access path rebuilt by STP inference retains the command's 'allowDiskUse'.
 * @tags: [
 * requires_fcv_91,
 * requires_sbe,
 * featureFlagPathArrayness
 * ]
 */

import {getWinningPlanFromExplain, getQueryPlanner} from "jstests/libs/query/analyze_plan.js";
import {
    runTestWithUnorderedComparison,
    setNonArrayValidator,
} from "jstests/libs/query/join_utils.js";
import {getSbePlanStages} from "jstests/libs/query/sbe_explain_helpers.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

let conn = MongoRunner.runMongod({
    setParameter: {
        featureFlagPathArrayness: true,
        featureFlagQueryTypeInference: true,
        internalEnableJoinOptimization: true,
    },
});

const db = conn.getDB("test");

const collA = db[jsTestName() + "A"];
const collB = db[jsTestName() + "B"];
const collC = db[jsTestName() + "C"];
const collD = db[jsTestName() + "C"];

collA.drop();
collB.drop();
collC.drop();

let docs = [];
for (let i = 0; i < 100; i++) {
    docs.push({
        _id: i,
        a: i,
        b: i,
        c: i,
        d: i,
        x: i,
        y: i,
        str_1: (i + 4).toString(),
        str_2: (i + 4).toString(),
    });
}
assert.commandWorked(collA.insertMany(docs));
assert.commandWorked(collB.insertMany(docs));
assert.commandWorked(collC.insertMany(docs));

for (const coll of [collA, collB, collC]) {
    setNonArrayValidator(coll, ["a", "b", "c", "d", "x", "y", "str_1", "str_2"]);
}

function extractFilters(plan) {
    const filters = {};

    function traverse(node) {
        if (!node || typeof node !== "object") return;

        if (node.filter !== undefined && node.nss) {
            filters[node.nss.slice(-1)] = node.filter;
        }

        if (Array.isArray(node.inputStages)) {
            for (const child of node.inputStages) {
                traverse(child);
            }
        }
        if (node.inputStage) {
            traverse(node.inputStage);
        }
    }

    traverse(plan);
    return filters;
}

function runTest({pipeline, expectedFilters, expectedResults}) {
    const explain = collA.explain().aggregate(pipeline);

    const queryPlanner = getQueryPlanner(explain);

    const usedJoinOptimization = queryPlanner.winningPlan.hasOwnProperty("usedJoinOptimization")
        ? queryPlanner.winningPlan.usedJoinOptimization
        : false;
    assert(usedJoinOptimization, "Join optimizer was not used as expected: " + tojson(explain));

    const winningPlan = getWinningPlanFromExplain(explain);
    const filters = extractFilters(winningPlan);

    assert.sameMembers(Object.keys(filters), Object.keys(expectedFilters));
    for (const key of Object.keys(expectedFilters)) {
        assert.eq(filters[key], expectedFilters[key]);
    }

    // Verify results are the same with joinOpt off and on.
    runTestWithUnorderedComparison({
        db,
        description: "infer single table predicates",
        coll: collA,
        pipeline,
        expectedResults,
        expectedUsedJoinOptimization: true,
    });
}

// Simplest STP example: for join A.a = B.a and STP B.a = 3, we can infer access path A.a = 3
runTest({
    pipeline: [
        {
            $lookup: {
                from: collB.getName(),
                localField: "a",
                foreignField: "a",
                pipeline: [{$match: {a: 3}}],
                as: "joinedB",
            },
        },
        {$unwind: "$joinedB"},
    ],
    expectedFilters: {
        A: {
            "a": {
                "$eq": 3,
            },
        },
        B: {
            "a": {
                "$eq": 3,
            },
        },
    },
    expectedResults: [
        {
            "_id": 3,
            "a": 3,
            "b": 3,
            "c": 3,
            "d": 3,
            "x": 3,
            "y": 3,
            "str_1": "7",
            "str_2": "7",
            "joinedB": {
                "_id": 3,
                "a": 3,
                "b": 3,
                "c": 3,
                "d": 3,
                "x": 3,
                "y": 3,
                "str_1": "7",
                "str_2": "7",
            },
        },
    ],
});

// We do not support propagating $or predicates. For join A.a = B.b and STP B.b = 7 or 8, we do not propagate infer A.a = 7 or 8.
runTest({
    pipeline: [
        {
            $lookup: {
                from: collB.getName(),
                localField: "a",
                foreignField: "b",
                pipeline: [
                    {
                        $match: {
                            $expr: {
                                $or: [{$eq: ["$b", 7]}, {$eq: ["$b", 8]}],
                            },
                        },
                    },
                ],
                as: "joinedB",
            },
        },
        {$unwind: "$joinedB"},
    ],
    expectedFilters: {
        A: {},
        B: {
            "$and": [
                {
                    "$expr": {
                        "$or": [
                            {
                                "$eq": [
                                    "$b",
                                    {
                                        "$const": 7,
                                    },
                                ],
                            },
                            {
                                "$eq": [
                                    "$b",
                                    {
                                        "$const": 8,
                                    },
                                ],
                            },
                        ],
                    },
                },
            ],
        },
    },
    expectedResults: [
        {
            "_id": 7,
            "a": 7,
            "b": 7,
            "c": 7,
            "d": 7,
            "x": 7,
            "y": 7,
            "str_1": "11",
            "str_2": "11",
            "joinedB": {
                "_id": 7,
                "a": 7,
                "b": 7,
                "c": 7,
                "d": 7,
                "x": 7,
                "y": 7,
                "str_1": "11",
                "str_2": "11",
            },
        },
        {
            "_id": 8,
            "a": 8,
            "b": 8,
            "c": 8,
            "d": 8,
            "x": 8,
            "y": 8,
            "str_1": "12",
            "str_2": "12",
            "joinedB": {
                "_id": 8,
                "a": 8,
                "b": 8,
                "c": 8,
                "d": 8,
                "x": 8,
                "y": 8,
                "str_1": "12",
                "str_2": "12",
            },
        },
    ],
});

// Simplest $and case: join A.a = B.b and A.str_1 = B.str_2 where B.b = 5 and B.str_2 = 9.
// We can infer A.a = 5 and A.str_1 = 9.
runTest({
    pipeline: [
        {
            $lookup: {
                from: collB.getName(),
                let: {a_val: "$a", str1_val: "$str_1"},
                pipeline: [
                    {
                        $match: {
                            $and: [
                                {b: 5},
                                {str_2: "9"},
                                {
                                    $expr: {
                                        $and: [
                                            {$eq: ["$b", "$$a_val"]},
                                            {$eq: ["$str_2", "$$str1_val"]},
                                        ],
                                    },
                                },
                            ],
                        },
                    },
                ],
                as: "joinedB",
            },
        },
        {$unwind: "$joinedB"},
    ],
    expectedFilters: {
        A: {
            "$and": [
                {
                    "a": {
                        "$eq": 5,
                    },
                },
                {
                    "str_1": {
                        "$eq": "9",
                    },
                },
            ],
        },
        B: {
            "$and": [
                {
                    "b": {
                        "$eq": 5,
                    },
                },
                {
                    "str_2": {
                        "$eq": "9",
                    },
                },
            ],
        },
    },
    expectedResults: [
        {
            "_id": 5,
            "a": 5,
            "b": 5,
            "c": 5,
            "d": 5,
            "x": 5,
            "y": 5,
            "str_1": "9",
            "str_2": "9",
            "joinedB": {
                "_id": 5,
                "a": 5,
                "b": 5,
                "c": 5,
                "d": 5,
                "x": 5,
                "y": 5,
                "str_1": "9",
                "str_2": "9",
            },
        },
    ],
});

// Let's make it a little harder!
// For joins A.a = B.a, A.str_1 = B.str_1 and C.a = B.a and STP B.a = 3 and B.str_1 = "7", we
// can infer A.a = 3, A.str_1 = "7" and C.a = 3. The $expr STPs are inferred with $eq semantics.
runTest({
    pipeline: [
        {
            $lookup: {
                from: collB.getName(),
                as: "joined",
                let: {a_val: "$a", str1_val: "$str_1"},
                pipeline: [
                    {
                        $match: {
                            $expr: {
                                $and: [
                                    {$eq: ["$a", "$$a_val"]},
                                    {$eq: ["$str_1", "$$str1_val"]},
                                    {$eq: ["$a", 3]},
                                    {$eq: ["$str_1", "7"]},
                                ],
                            },
                        },
                    },
                ],
            },
        },
        {$unwind: "$joined"},
        {
            $lookup: {
                from: collC.getName(),
                localField: "joined.a",
                foreignField: "a",
                as: "final",
            },
        },
        {$unwind: "$final"},
    ],
    expectedFilters: {
        A: {"$and": [{"a": {"$eq": 3}}, {"str_1": {"$eq": "7"}}]},
        B: {
            "$and": [
                {
                    "$expr": {
                        "$and": [
                            {
                                "$eq": [
                                    "$a",
                                    {
                                        "$const": 3,
                                    },
                                ],
                            },
                            {
                                "$eq": [
                                    "$str_1",
                                    {
                                        "$const": "7",
                                    },
                                ],
                            },
                        ],
                    },
                },
            ],
        },
        C: {"a": {"$eq": 3}},
    },
    expectedResults: [
        {
            "_id": 3,
            "a": 3,
            "b": 3,
            "c": 3,
            "d": 3,
            "x": 3,
            "y": 3,
            "str_1": "7",
            "str_2": "7",
            "joined": {
                "_id": 3,
                "a": 3,
                "b": 3,
                "c": 3,
                "d": 3,
                "x": 3,
                "y": 3,
                "str_1": "7",
                "str_2": "7",
            },
            "final": {
                "_id": 3,
                "a": 3,
                "b": 3,
                "c": 3,
                "d": 3,
                "x": 3,
                "y": 3,
                "str_1": "7",
                "str_2": "7",
            },
        },
    ],
});

/*
 * An access path rebuilt by STP inference must retain the command's 'allowDiskUse'.
 */

runWithParamsAllNonConfigNodes(
    db,
    {
        internalQuerySlotBasedExecutionHashJoinApproxMemoryUseInBytesBeforeSpill: 1,
        allowDiskUseByDefault: true,
    },
    () => {
        // Force the foreign collection (node 1) as the base node.
        const foreignBaseHint = {
            perSubsetLevelMode: [
                {level: NumberInt(0), hint: {node: NumberInt(1)}, mode: "CHEAPEST"},
                {
                    level: NumberInt(1),
                    hint: {node: NumberInt(0), isLeftChild: false},
                    mode: "CHEAPEST",
                },
            ],
        };
        const foreignBaseLookup = {
            $lookup: {
                from: collB.getName(),
                localField: "a",
                foreignField: "b",
                as: "joinedB",
            },
        };
        // $match a=5 is inferred onto the hinted base (foreign) node as b=5, rebuilding its access path.
        const hintedWithInference = [
            {$_internalJoinHint: foreignBaseHint},
            {$match: {a: 5}},
            foreignBaseLookup,
            {$unwind: "$joinedB"},
        ];
        // same plan shape, but nothing is inferred, so no access path is rebuilt.
        const hintedWithoutInference = [
            {$_internalJoinHint: foreignBaseHint},
            foreignBaseLookup,
            {$unwind: "$joinedB"},
        ];

        // Force every join to be a hash join so the rebuilt access path must spill.
        const forcedHJ = {
            querySettings: {
                queryKnobs: {enableNestedLoopJoin: false, enableIndexedNestedLoopJoin: false},
            },
        };

        function getLeftmostLeafNss(explain) {
            let node = getWinningPlanFromExplain(explain);
            while (true) {
                if (Array.isArray(node.inputStages) && node.inputStages.length > 0) {
                    node = node.inputStages[0];
                } else if (node.inputStage) {
                    node = node.inputStage;
                } else {
                    return node.nss;
                }
            }
        }

        const explain = collA
            .explain("executionStats")
            .aggregate(hintedWithInference, {allowDiskUse: true, ...forcedHJ});

        const queryPlanner = getQueryPlanner(explain);
        assert(
            queryPlanner.winningPlan.usedJoinOptimization,
            "Join optimizer was not used as expected",
            {explain},
        );
        assert.eq(
            collB.getFullName(),
            getLeftmostLeafNss(explain),
            "expected the foreign collection to be the join base node",
            {explain},
        );

        const filters = extractFilters(getWinningPlanFromExplain(explain));
        assert.eq(filters["B"], {"b": {"$eq": 5}}, "expected the inferred predicate on B", {
            filters,
        });

        const hashJoins = getSbePlanStages(explain, "hj");
        assert.gt(hashJoins.length, 0, "expected a hash join stage", {explain});
        assert(
            hashJoins.some((hj) => hj.usedDisk),
            "expected the hash join to spill",
            {hashJoins},
        );

        assert.eq(
            1,
            collA.aggregate(hintedWithInference, {allowDiskUse: true, ...forcedHJ}).toArray()
                .length,
        );
        // 'allowDiskUseByDefault' is set, so omitting the flag behaves like 'allowDiskUse: true'.
        assert.eq(1, collA.aggregate(hintedWithInference, forcedHJ).toArray().length);

        runWithParamsAllNonConfigNodes(db, {allowDiskUseByDefault: false}, () => {
            assert.throwsWithCode(
                () => collA.aggregate(hintedWithInference, forcedHJ).toArray(),
                ErrorCodes.QueryExceededMemoryLimitNoDiskUseAllowed,
            );
        });
        assert.throwsWithCode(
            () =>
                collA.aggregate(hintedWithInference, {allowDiskUse: false, ...forcedHJ}).toArray(),
            ErrorCodes.QueryExceededMemoryLimitNoDiskUseAllowed,
        );

        assert.eq(
            100,
            collA.aggregate(hintedWithoutInference, {allowDiskUse: true, ...forcedHJ}).toArray()
                .length,
        );
        assert.throwsWithCode(
            () =>
                collA
                    .aggregate(hintedWithoutInference, {allowDiskUse: false, ...forcedHJ})
                    .toArray(),
            ErrorCodes.QueryExceededMemoryLimitNoDiskUseAllowed,
        );
    },
);

{
    const local = db[jsTestName() + "_null_local"];
    const foreign = db[jsTestName() + "_null_foreign"];
    local.drop();
    foreign.drop();
    assert.commandWorked(local.insertMany([{_id: 0, a: null}, {_id: 1}]));
    assert.commandWorked(foreign.insertMany([{_id: 0, b: null}, {_id: 1}]));
    assert.commandWorked(local.createIndex({a: 1}));
    assert.commandWorked(foreign.createIndex({b: 1}));

    runTestWithUnorderedComparison({
        db,
        description: "$expr null predicate on the base collection",
        coll: local,
        pipeline: [
            {$match: {$expr: {$eq: ["$a", null]}}},
            {$lookup: {from: foreign.getName(), localField: "a", foreignField: "b", as: "f"}},
            {$unwind: "$f"},
        ],
        expectedResults: [
            {_id: 0, a: null, f: {_id: 0, b: null}},
            {_id: 0, a: null, f: {_id: 1}},
        ],
        expectedUsedJoinOptimization: true,
    });

    runTestWithUnorderedComparison({
        db,
        description: "$expr null predicate in the $lookup sub-pipeline",
        coll: local,
        pipeline: [
            {
                $lookup: {
                    from: foreign.getName(),
                    localField: "a",
                    foreignField: "b",
                    pipeline: [{$match: {$expr: {$eq: ["$b", null]}}}],
                    as: "f",
                },
            },
            {$unwind: "$f"},
        ],
        expectedResults: [
            {_id: 0, a: null, f: {_id: 0, b: null}},
            {_id: 1, f: {_id: 0, b: null}},
        ],
        expectedUsedJoinOptimization: true,
    });
}

MongoRunner.stopMongod(conn);
