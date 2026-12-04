/**
 * Utility functions for join optimization tests.
 */
import {
    getQueryPlanner,
    getAllPlanStages,
    getWinningPlanFromExplain,
    getPlanStage,
} from "jstests/libs/query/analyze_plan.js";
import {
    getParameter,
    runWithParamsAllNonConfigNodes,
    setParameter,
} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {getLatestProfilerEntry} from "jstests/libs/profiler.js";

/**
 * Names of the join optimizer's stages in explain.
 */
export const JoinOptStage = Object.freeze({
    kHashJoin: "HASH_JOIN",
    kNestedLoopJoin: "NESTED_LOOP_JOIN",
    kIndexedNestedLoopJoin: "INDEXED_NESTED_LOOP_JOIN",
    kIndexProbe: "INDEX_PROBE",
});

/**
 * Enables query type inference and returns a cleanup callback that restores the previous value.
 */
export function enableQueryTypeInference(db) {
    const conn = db.getMongo();
    const original = getParameter(conn, "featureFlagQueryTypeInference").value;
    assert.commandWorked(setParameter(conn, "featureFlagQueryTypeInference", true));
    return () =>
        assert.commandWorked(setParameter(conn, "featureFlagQueryTypeInference", original));
}

/**
 * Replaces the collection's validator with a constraint validator excluding arrays at the given
 * paths and all their prefixes.
 * 'coll' represents the collection whose validator and validation level will be changed.
 * 'paths' represents the Field paths, possibly dotted (e.g. "a.b" constrains both "a" and "a.b").
 */
export function setNonArrayValidator(coll, paths) {
    const nonArrayPaths = new Set();
    for (const path of paths) {
        const components = path.split(".");
        for (let i = 1; i <= components.length; ++i) {
            nonArrayPaths.add(components.slice(0, i).join("."));
        }
    }

    const db = coll.getDB();
    const collMod = (options) =>
        assert.commandWorked(db.runCommand({collMod: coll.getName(), ...options}));
    const validator = {
        $and: [...nonArrayPaths].map((path) => ({[path]: {$not: {$type: "array"}}})),
    };

    // Constraint validation requires preparing a strict validator before upgrading its level.
    collMod({validator, validationLevel: "strict"});
    collMod({prepareConstraintValidationLevel: true});
    collMod({validationLevel: "constraint"});
}

/**
 * Returns {hits, misses, invalidations, replans} from serverStatus.metrics.query.planCache.join.
 */
export function joinPlanCacheStats(db) {
    const planCache = db.serverStatus().metrics.query.planCache;
    assert(planCache.hasOwnProperty("join"), "missing metrics.query.planCache.join", {planCache});
    const join = planCache.join;
    return {
        hits: join.hits,
        misses: join.misses,
        invalidations: join.invalidations,
        replans: join.replans,
    };
}

/**
 * Runs 'fn' and returns the change in the join plan cache counters during its execution:
 * {hitDelta, missDelta, invalidationDelta, replanDelta}.
 */
export function joinPlanCacheStatsDelta(db, fn) {
    const before = joinPlanCacheStats(db);
    fn();
    const after = joinPlanCacheStats(db);
    return {
        hitDelta: after.hits - before.hits,
        missDelta: after.misses - before.misses,
        invalidationDelta: after.invalidations - before.invalidations,
        replanDelta: after.replans - before.replans,
    };
}

/**
 * Returns {numEntries, estimatedSizeBytes} from serverStatus.metrics.query.planCache.join.
 */
export function joinPlanCacheOccupancy(db) {
    const entries = db
        .getSiblingDB("admin")
        .aggregate([{$joinPlanCacheStats: {}}])
        .toArray();
    let estimatedSizeBytes = 0;
    for (const entry of entries) {
        estimatedSizeBytes += Number(entry.estimatedSizeBytes);
    }
    return {numEntries: entries.length, estimatedSizeBytes};
}

/**
 * Asserts that the join plan cache stats change by the expected amounts during the execution of 'fn'.
 */
export function assertJoinPlanCacheStats({
    db,
    fn,
    expectedHits,
    expectedMisses,
    expectedInvalidations = 0,
}) {
    const {hitDelta, missDelta, invalidationDelta} = joinPlanCacheStatsDelta(db, fn);
    assert.eq(hitDelta, expectedHits, "unexpected join plan cache hits", {
        expectedHits,
        hitDelta,
    });
    assert.eq(missDelta, expectedMisses, "unexpected join plan cache misses", {
        expectedMisses,
        missDelta,
    });
    assert.eq(
        invalidationDelta,
        expectedInvalidations,
        "unexpected join plan cache invalidations",
        {expectedInvalidations, invalidationDelta},
    );
}

// Runs the given test case with join optimization enabled and disabled, verifies that the results
// match expectedResults with UNORDERED comparison, and checks whether the join optimizer was used as expected.
export function runTestWithUnorderedComparison({
    db,
    description,
    coll,
    pipeline,
    expectedResults,
    expectedUsedJoinOptimization,
    additionalJoinParams = {},
    expectedNumJoinStages = -1,
}) {
    print(`Running test: ${description} with additional join params ${additionalJoinParams}`);

    const originalResults = runWithParamsAllNonConfigNodes(
        db,
        {internalEnableJoinOptimization: false},
        () => {
            return coll.aggregate(pipeline).toArray();
        },
    );
    assert.sameMembers(originalResults, expectedResults);

    const joinParams = {internalEnableJoinOptimization: true, ...additionalJoinParams};
    const joinOptResults = runWithParamsAllNonConfigNodes(db, joinParams, () => {
        return coll.aggregate(pipeline).toArray();
    });
    assert.sameMembers(joinOptResults, expectedResults);

    const explain = runWithParamsAllNonConfigNodes(db, joinParams, () => {
        return coll.explain().aggregate(pipeline);
    });
    print(`Explain: ${tojson(explain)}`);
    const winningPlan = getQueryPlanner(explain).winningPlan;

    const usedJoinOptimization = winningPlan.hasOwnProperty("usedJoinOptimization")
        ? winningPlan.usedJoinOptimization
        : false;
    assert.eq(expectedUsedJoinOptimization, usedJoinOptimization, winningPlan);

    const joinStages = getAllPlanStages(getWinningPlanFromExplain(explain)).filter(
        plannerStageIsJoinOptNode,
    );
    if (expectedUsedJoinOptimization) {
        assert.gt(
            joinStages.length,
            0,
            `Expected to find some join opt stages, found none: ` + tojson(explain),
        );
        if (expectedNumJoinStages > 0) {
            assert.eq(
                joinStages.length,
                expectedNumJoinStages,
                `Expected ${expectedNumJoinStages} join opt stages: ` + tojson(explain),
            );
        }
    } else {
        assert.eq(joinStages.length, 0, `Expected no join opt stages: ` + tojson(explain));
    }
}

/**
 * Ensures the winning query plan used a hash join.
 */
export function usedHashJoinEmbedding(explain) {
    const stages = getAllPlanStages(getWinningPlanFromExplain(explain)).map((stage) => stage.stage);
    return stages.includes(JoinOptStage.kHashJoin);
}
/**
 * Ensures the winning query plan used a indexed nested loop join.
 */
export function usedIndexedNestLoopJoinEmbedding(explain) {
    const stages = getAllPlanStages(getWinningPlanFromExplain(explain)).map((stage) => stage.stage);
    return stages.includes(JoinOptStage.kIndexedNestedLoopJoin);
}
/**
 * Ensures the winning query plan used a nested loop join.
 */
export function usedNestedLoopJoinEmbedding(explain) {
    const stages = getAllPlanStages(getWinningPlanFromExplain(explain)).map((stage) => stage.stage);
    return stages.includes(JoinOptStage.kNestedLoopJoin);
}

/**
 * Returns an abbreviation for a join embedding stage name, or the original name
 * if it is not a join stage.
 */
export function joinStageAbbreviation(stage) {
    switch (stage.stage) {
        case JoinOptStage.kHashJoin:
            return "HJ";
        case JoinOptStage.kNestedLoopJoin:
            return "NLJ";
        case JoinOptStage.kIndexedNestedLoopJoin:
            // Note: right child MUST include index probe.
            return `INLJ {${[...stage.probePredicates].join(", ")}}`;
        default:
            return stage.stage;
    }
}

export function plannerStageIsJoinOptNode(stageObj) {
    return (
        stageObj.stage.includes(JoinOptStage.kNestedLoopJoin) ||
        stageObj.stage.includes(JoinOptStage.kIndexedNestedLoopJoin) ||
        stageObj.stage.includes(JoinOptStage.kHashJoin)
    );
}

/**
 * Returns a boolean that indicates if the explain showed that join optimization was used.
 */
export function joinOptUsed(explain) {
    const winningPlanStats = getQueryPlanner(explain).winningPlan;

    if (winningPlanStats.usedJoinOptimization === false) {
        return false;
    }

    return (
        winningPlanStats.usedJoinOptimization &&
        (usedHashJoinEmbedding(explain) ||
            usedIndexedNestLoopJoinEmbedding(explain) ||
            usedNestedLoopJoinEmbedding(explain))
    );
}

/**
 * Asserts that the join optimizer was used and every join node uses the expected method.
 */
export function assertAllJoinsUseMethod(explain, expectedMethod) {
    assert(joinOptUsed(explain), "Expected join optimization to be used: " + tojson(explain));

    const joinStages = getAllPlanStages(getWinningPlanFromExplain(explain)).filter(
        plannerStageIsJoinOptNode,
    );
    assert.gt(joinStages.length, 0, "Expected at least one join stage: " + tojson(explain));

    for (const stage of joinStages) {
        assert(
            joinStageAbbreviation(stage).startsWith(expectedMethod),
            `Expected all joins to be ${expectedMethod}, but found ${stage.stage}`,
        );
    }
}

/**
 * Hooks 'actionFun' to run before the body of 'prototype[funName]'.
 * 'actionFun' receives the same args as the wrapped function.
 * Returns a cleanup function which restores the original 'funName'.
 */
function insertBeforeHook(prototype, funName, actionFun) {
    const originalFun = prototype[funName];
    assert.eq(typeof originalFun, "function");
    prototype[funName] = function (...args) {
        actionFun.call(this, ...args);
        return originalFun.call(this, ...args);
    };
    return () => {
        prototype[funName] = originalFun;
    };
}

/**
 * Hooks fsync before relevant commands run, ensuring stable on-disk size when join-opt runs.
 * Returns a cleanup function which removes the hooks.
 */
function hookFsyncForJoinOpt() {
    const fsync = function () {
        assert.commandWorked(this.getDB().adminCommand({fsync: 1}));
    };
    const unhookAggregate = insertBeforeHook(DBCollection.prototype, "aggregate", fsync);
    const unhookExplain = insertBeforeHook(DBCollection.prototype, "explain", fsync);

    return () => {
        unhookAggregate();
        unhookExplain();
    };
}

/**
 * Runs 'pipeline' on 'coll' and returns its results along with the plan summary the server recorded
 * for the execution, as reported in the slow query log and the profiler.
 */
export function runPipelineAndGetPlanSummary(coll, pipeline) {
    const db = coll.getDB();
    const previousProfilingLevel = assert.commandWorked(db.setProfilingLevel(2)).was;
    try {
        const results = coll.aggregate(pipeline).toArray();
        const entry = getLatestProfilerEntry(db, {
            op: "command",
            ns: coll.getFullName(),
            "command.aggregate": coll.getName(),
            "command.pipeline": {$exists: true},
        });
        assert(entry.hasOwnProperty("planSummary"), "no planSummary was profiled", {entry});
        return {results, planSummary: entry.planSummary};
    } finally {
        assert.commandWorked(db.setProfilingLevel(previousProfilingLevel));
    }
}

/**
 * Restores join-opt parameters to state before test.
 */
export function joinTestWrapper(db, testFun) {
    const params = assert.commandWorked(
        db.adminCommand({
            getParameter: 1,
            internalEnableJoinOptimization: 1,
            internalJoinReorderMode: 1,
            internalJoinPlanTreeShape: 1,
            internalMaxNodesInJoinGraph: 1,
            internalMaxEdgesInJoinGraph: 1,
            internalMaxNumberNodesConsideredForImplicitEdges: 1,
            internalJoinPlanSamplingSize: 1,
            internalJoinEnumerateCollScanPlans: 1,
            internalMinAllPlansEnumerationSubsetLevel: 1,
            internalMaxAllPlansEnumerationSubsetLevel: 1,
            internalJoinOptimizationSamplingCEMethod: 1,
            internalEnableHashJoin: 1,
            internalEnableNestedLoopJoin: 1,
            internalEnableIndexedNestedLoopJoin: 1,
            internalEnableDetailedJoinExplain: 1,
        }),
    );
    delete params.ok;
    delete params.operationTime;

    const unhookFsync = hookFsyncForJoinOpt();
    try {
        testFun();
    } finally {
        unhookFsync();
        assert.commandWorked(db.adminCommand({setParameter: 1, ...params}));
    }
}
