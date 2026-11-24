/**
 * Tests that the join method query knobs (enableHashJoin, enableNestedLoopJoin,
 * enableIndexedNestedLoopJoin) restrict which join methods the join optimizer enumerates.
 * Disabling two of them forces the remaining one; disabling all three drops the conflicting
 * settings (with a warning) and the query is planned with all methods enabled.
 *
 * @tags: [
 *   requires_fcv_91,
 *   requires_sbe
 * ]
 */

import {
    assertAllJoinsUseMethod,
    joinTestWrapper,
    JoinOptStage,
} from "jstests/libs/query/join_utils.js";
import {
    getAllPlanStages,
    getRejectedPlans,
    getWinningPlanFromExplain,
} from "jstests/libs/query/analyze_plan.js";

const conn = MongoRunner.runMongod({
    setParameter: {featureFlagPathArrayness: true, internalEnableJoinOptimization: true},
});
const db = conn.getDB(jsTestName());

const coll = db[jsTestName()];
const foreign1 = db[jsTestName() + "_foreign1"];
const foreign2 = db[jsTestName() + "_foreign2"];

coll.drop();
foreign1.drop();
foreign2.drop();

assert.commandWorked(
    coll.insertMany([
        {_id: 0, a: 1, b: "foo"},
        {_id: 1, a: 2, b: "bar"},
        {_id: 2, a: 2, b: "foo"},
    ]),
);
// Add index for multikeyness info for path arrayness.
assert.commandWorked(coll.createIndex({dummy: 1, a: 1, b: 1}));

assert.commandWorked(
    foreign1.insertMany([
        {_id: 0, a: 1, c: "x"},
        {_id: 1, a: 2, c: "y"},
    ]),
);
// Add index for multikeyness info for path arrayness.
assert.commandWorked(foreign1.createIndex({dummy: 1, a: 1, c: 1}));

assert.commandWorked(
    foreign2.insertMany([
        {_id: 0, b: "foo", d: 10},
        {_id: 1, b: "bar", d: 20},
    ]),
);
// Add index for multikeyness info for path arrayness.
assert.commandWorked(foreign2.createIndex({dummy: 1, b: 1, d: 1}));

const singleJoinPipeline = [
    {$lookup: {from: foreign1.getName(), as: "f1", localField: "a", foreignField: "a"}},
    {$unwind: "$f1"},
];

const twoJoinPipeline = [
    {$lookup: {from: foreign1.getName(), as: "f1", localField: "a", foreignField: "a"}},
    {$unwind: "$f1"},
    {$lookup: {from: foreign2.getName(), as: "f2", localField: "b", foreignField: "b"}},
    {$unwind: "$f2"},
];

const enumerators = [
    {
        name: "bottomUp (CHEAPEST)",
        params: {internalJoinReorderMode: "bottomUp"},
        joinPlanTreeShape: "leftDeep",
    },
    {
        name: "bottomUp (ALL)",
        params: {
            internalJoinReorderMode: "bottomUp",
            internalMinAllPlansEnumerationSubsetLevel: 0,
        },
        joinPlanTreeShape: "leftDeep",
    },
    // TODO SERVER-139747: Make random plan enumeration respect query settings.
    // {name: "random", params: {internalJoinReorderMode: "random", internalRandomJoinOrderSeed: 42}},
];

// The query knobs that leave only 'method' enabled.
const forcedMethodQueryKnobs = {
    HJ: {enableNestedLoopJoin: false, enableIndexedNestedLoopJoin: false},
    NLJ: {enableHashJoin: false, enableIndexedNestedLoopJoin: false},
    INLJ: {enableHashJoin: false, enableNestedLoopJoin: false},
};

const joinMethodStages = {
    HJ: JoinOptStage.kHashJoin,
    NLJ: JoinOptStage.kNestedLoopJoin,
    INLJ: JoinOptStage.kIndexedNestedLoopJoin,
};

function internalKnobName(knob) {
    return "internal" + knob[0].toUpperCase() + knob.slice(1);
}

function testWithKnobsAndWithSettings(knobs, fn) {
    fn({querySettings: {queryKnobs: knobs}});

    joinTestWrapper(db, () => {
        // Clear plan cache so we don't reuse the previous entry (query knobs not encoded, only query settings are).
        assert.commandWorked(db.getSiblingDB("admin").adminCommand({clearJoinPlanCache: 1}));
        const params = Object.fromEntries(
            Object.entries(knobs).map(([knob, value]) => [internalKnobName(knob), value]),
        );
        assert.commandWorked(db.adminCommand({setParameter: 1, ...params}));
        fn({});
    });
}

/**
 * Runs a forced join method test with both the bottom-up and random enumerators. Asserts that every
 * join node in the plan uses 'forcedMethod'.
 */
function runForcedJoinMethodTest(pipeline, forcedMethod) {
    for (const {name, params, joinPlanTreeShape} of enumerators) {
        jsTest.log.info(`Force ${forcedMethod} with ${name} enumerator`);
        assert.commandWorked(db.adminCommand({setParameter: 1, ...params}));
        const knobs = {
            ...forcedMethodQueryKnobs[forcedMethod],
            ...(joinPlanTreeShape ? {joinPlanTreeShape} : {}),
        };

        testWithKnobsAndWithSettings(knobs, (aggOptions) => {
            const explain = coll.explain().aggregate(pipeline, aggOptions);
            assertAllJoinsUseMethod(explain, forcedMethod);
        });
    }
}

/**
 * Asserts that forcing the given join method causes an error with both enumerators.
 */
function assertForcedMethodFails(pipeline, forcedMethod) {
    for (const {name, params, joinPlanTreeShape} of enumerators) {
        jsTest.log.info(`Force ${forcedMethod} with ${name} enumerator (expect failure)`);
        assert.commandWorked(db.adminCommand({setParameter: 1, ...params}));
        const knobs = {
            ...forcedMethodQueryKnobs[forcedMethod],
            ...(joinPlanTreeShape ? {joinPlanTreeShape} : {}),
        };

        testWithKnobsAndWithSettings(knobs, (aggOptions) => {
            assert.throwsWithCode(
                () => coll.aggregate(pipeline, aggOptions).toArray(),
                ErrorCodes.QueryRejectedBySettings,
            );
        });
    }
}

/**
 * Asserts that 'method' does not appear in any plan (winning or rejected) of the explain output.
 */
function assertMethodNotEnumerated(explain, method) {
    const plans = [getWinningPlanFromExplain(explain), ...getRejectedPlans(explain)];
    for (const plan of plans) {
        const stages = getAllPlanStages(plan).map((stage) => stage.stage);
        assert(
            !stages.includes(joinMethodStages[method]),
            `expected no ${joinMethodStages[method]} stage in plan`,
            {stages},
        );
    }
}

// Force HJ.
runForcedJoinMethodTest(singleJoinPipeline, "HJ");
runForcedJoinMethodTest(twoJoinPipeline, "HJ");

// Force NLJ.
runForcedJoinMethodTest(singleJoinPipeline, "NLJ");
runForcedJoinMethodTest(twoJoinPipeline, "NLJ");

// Force INLJ with indexes.
assert.commandWorked(foreign1.createIndex({a: 1}));
assert.commandWorked(foreign2.createIndex({b: 1}));

runForcedJoinMethodTest(singleJoinPipeline, "INLJ");
runForcedJoinMethodTest(twoJoinPipeline, "INLJ");

// Each knob on its own excludes its join method from enumeration. With all-plans enumeration,
// no winning or rejected plan may use the disabled method.
for (const [knob, method] of [
    ["enableHashJoin", "HJ"],
    ["enableNestedLoopJoin", "NLJ"],
    ["enableIndexedNestedLoopJoin", "INLJ"],
]) {
    jsTest.log.info(`Disable ${knob} with all-plans enumeration`);
    assert.commandWorked(
        db.adminCommand({
            setParameter: 1,
            internalJoinReorderMode: "bottomUp",
            internalMinAllPlansEnumerationSubsetLevel: 0,
        }),
    );

    testWithKnobsAndWithSettings({[knob]: false}, (aggOptions) => {
        const explain = coll.explain().aggregate(twoJoinPipeline, aggOptions);
        assertMethodNotEnumerated(explain, method);
    });
}

// In all of the following cases, we drop conflicting settings and pick the same plan as without these settings.
const conflictingTestCases = [
    // Disabling all three join methods drops the conflicting settings.
    {
        enableHashJoin: false,
        enableNestedLoopJoin: false,
        enableIndexedNestedLoopJoin: false,
    },
    // Disabling HJ + hinting rightDeep => conflict.
    {
        enableHashJoin: false,
        enableNestedLoopJoin: true,
        enableIndexedNestedLoopJoin: true,
        joinPlanTreeShape: "rightDeep",
    },
    {
        enableHashJoin: false,
        enableNestedLoopJoin: false,
        enableIndexedNestedLoopJoin: true,
        joinPlanTreeShape: "rightDeep",
    },
    {
        enableHashJoin: false,
        enableNestedLoopJoin: true,
        enableIndexedNestedLoopJoin: false,
        joinPlanTreeShape: "rightDeep",
    },
];
for (const testCase of conflictingTestCases) {
    const expectedRes = coll.aggregate(twoJoinPipeline).toArray();
    const expectedPlan = getWinningPlanFromExplain(coll.explain().aggregate(twoJoinPipeline));
    testWithKnobsAndWithSettings(testCase, (aggOptions) => {
        assert.eq(coll.aggregate(twoJoinPipeline, aggOptions).toArray(), expectedRes);
        assert.eq(
            getWinningPlanFromExplain(coll.explain().aggregate(twoJoinPipeline, aggOptions)),
            expectedPlan,
        );
    });
}

// Force INLJ without indexes.
assert.commandWorked(foreign1.dropIndex({a: 1}));
assert.commandWorked(foreign2.dropIndex({b: 1}));

assertForcedMethodFails(singleJoinPipeline, "INLJ");
assertForcedMethodFails(twoJoinPipeline, "INLJ");

MongoRunner.stopMongod(conn);
