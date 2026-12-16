/**
 * Tests the classic multi-planner and cached-plan trial stash byte budget
 * (internalQueryClassicPlanEvaluationMaxMemoryBytes).
 *
 * @tags: [
 *   requires_fcv_90,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";

const dbName = jsTestName();
const collName = jsTestName();
const kBudgetBytes = 1024 * 1024;

function startMongod(extraParams) {
    const params = Object.extend(
        {
            internalQueryFrameworkControl: "forceClassicEngine",
            internalQueryDisablePlanCache: true,
            internalQueryPlanRanker: "multiPlanning",
        },
        extraParams,
    );
    const conn = MongoRunner.runMongod({setParameter: params});
    assert.neq(null, conn, "mongod was unable to start with parameters", {params});
    return conn;
}

function setBudget(db, bytes) {
    assert.commandWorked(
        db.adminCommand({setParameter: 1, internalQueryClassicPlanEvaluationMaxMemoryBytes: bytes}),
    );
}

function getStoppingConditionMetrics(db) {
    return db.serverStatus().metrics.query.multiPlanner.stoppingCondition;
}

function insertLargeDocs(coll, numDocs, padBytes) {
    coll.drop();
    assert.commandWorked(coll.createIndex({a: 1}));
    assert.commandWorked(coll.createIndex({b: 1}));
    const pad = "x".repeat(padBytes);
    const batchSize = 20;
    for (let start = 0; start < numDocs; start += batchSize) {
        const batch = [];
        for (let i = start; i < Math.min(start + batchSize, numDocs); ++i) {
            batch.push({_id: i, a: 1, b: 1, pad: pad});
        }
        assert.commandWorked(coll.insertMany(batch));
    }
}

function assertStashLimitedInExplain(explain) {
    const plans = explain.queryPlanner.plans;
    assert.gt(plans.length, 0, "expected candidate plans in explain", {explain});
    const stashLimited = plans.filter(
        (plan) =>
            plan.multiPlanFinalizeStats &&
            plan.multiPlanFinalizeStats.stopCondition === "stashSizeLimit",
    );
    assert.gt(
        stashLimited.length,
        0,
        "expected at least one plan whose trial ended with stopCondition 'stashSizeLimit'",
        {explain},
    );
}

function summarizeResults(docs) {
    return docs.map((doc) => ({_id: doc._id, padLen: doc.pad ? doc.pad.length : doc.arr.length}));
}

describe("classic trial stash byte budget", function () {
    describe("stash_limit_observability", function () {
        let conn;
        let db;
        let coll;

        before(function () {
            conn = startMongod({internalQueryClassicPlanEvaluationMaxMemoryBytes: kBudgetBytes});
            db = conn.getDB(dbName);
            coll = db.getCollection(collName);
            insertLargeDocs(coll, 200, 256 * 1024);
        });

        after(function () {
            if (conn) {
                MongoRunner.stopMongod(conn);
            }
        });

        it("increments hitStashSizeLimit and reports stashSizeLimit in V3 explain", function () {
            const before = getStoppingConditionMetrics(db);
            const results = coll.find({a: 1, b: 1}).toArray();
            assert.eq(results.length, 200);
            const after = getStoppingConditionMetrics(db);
            assert.gt(
                after.hitStashSizeLimit,
                before.hitStashSizeLimit,
                "expected the classic multi-planner stash limit counter to increment",
                {before, after},
            );

            assertStashLimitedInExplain(
                assert.commandWorked(coll.find({a: 1, b: 1}).explain("plannerStats")),
            );
        });
    });

    describe("result_correctness_under_budget", function () {
        let conn;
        let db;
        let coll;

        before(function () {
            conn = startMongod({internalQueryClassicPlanEvaluationMaxMemoryBytes: 0});
            db = conn.getDB(dbName);
            coll = db.getCollection(collName);
            insertLargeDocs(coll, 200, 256 * 1024);
        });

        after(function () {
            if (conn) {
                MongoRunner.stopMongod(conn);
            }
        });

        it("returns identical sorted find results for tiny and disabled budgets", function () {
            // A budget smaller than a single document must not change the result set or its order.
            setBudget(db, 1024);
            const tinyFind = coll.find({a: 1, b: 1}).sort({_id: 1}).toArray();
            setBudget(db, 0);
            const unlimitedFind = coll.find({a: 1, b: 1}).sort({_id: 1}).toArray();
            assert.eq(tinyFind.length, 200);
            assert.eq(summarizeResults(tinyFind), summarizeResults(unlimitedFind));
            for (let i = 0; i < tinyFind.length; ++i) {
                assert.eq(tinyFind[i]._id, i);
            }
        });

        it("returns all expected rows for the SERVER-141294-shaped aggregation", function () {
            // Aggregation over documents with large nested arrays.
            const aggColl = db.getCollection(collName + "_agg");
            aggColl.drop();
            assert.commandWorked(aggColl.createIndex({a: 1}));
            assert.commandWorked(aggColl.createIndex({b: 1}));
            const numAggDocs = 30;
            const arrLen = 4;
            const elemPad = "y".repeat(64 * 1024);
            for (let i = 0; i < numAggDocs; ++i) {
                const arr = [];
                for (let j = 0; j < arrLen; ++j) {
                    arr.push({k: j, keep: j % 2 === 0, pad: elemPad});
                }
                assert.commandWorked(aggColl.insertOne({_id: i, a: 1, b: 1, arr: arr}));
            }
            const pipeline = [
                {$match: {a: 1, b: 1}},
                {$project: {_id: 1, arr: 1}},
                {$unwind: "$arr"},
                {$match: {"arr.keep": true}},
                {$sort: {_id: 1, "arr.k": 1}},
                {$project: {_id: 0, k: "$arr.k"}},
            ];
            const expected = [];
            for (let i = 0; i < numAggDocs; ++i) {
                for (let j = 0; j < arrLen; ++j) {
                    if (j % 2 === 0) {
                        expected.push({k: j});
                    }
                }
            }
            setBudget(db, kBudgetBytes);
            const beforeAgg = getStoppingConditionMetrics(db);
            const tinyAgg = aggColl.aggregate(pipeline).toArray();
            const afterAgg = getStoppingConditionMetrics(db);
            assert.gt(
                afterAgg.hitStashSizeLimit,
                beforeAgg.hitStashSizeLimit,
                "expected the aggregation's first $match trial to hit the stash byte budget",
                {beforeAgg, afterAgg},
            );
            setBudget(db, 0);
            const unlimitedAgg = aggColl.aggregate(pipeline).toArray();
            assert.eq(tinyAgg, expected);
            assert.eq(tinyAgg, unlimitedAgg);
        });
    });

    describe("budget_zero_parity", function () {
        let baselineConn;
        let conn;
        let db;
        let coll;
        let baselineResults;

        before(function () {
            // Baseline: default budget (no knob override).
            baselineConn = startMongod({});
            const baselineDb = baselineConn.getDB(dbName);
            const baselineColl = baselineDb.getCollection(collName);
            insertLargeDocs(baselineColl, 200, 256 * 1024);
            baselineResults = summarizeResults(
                baselineColl.find({a: 1, b: 1}).sort({_id: 1}).toArray(),
            );
            MongoRunner.stopMongod(baselineConn);
            baselineConn = null;

            conn = startMongod({internalQueryClassicPlanEvaluationMaxMemoryBytes: 0});
            db = conn.getDB(dbName);
            coll = db.getCollection(collName);
            insertLargeDocs(coll, 200, 256 * 1024);
        });

        after(function () {
            if (baselineConn) {
                MongoRunner.stopMongod(baselineConn);
            }
            if (conn) {
                MongoRunner.stopMongod(conn);
            }
        });

        it("does not increment hitStashSizeLimit and matches the no-knob baseline", function () {
            const before = getStoppingConditionMetrics(db);
            const results = summarizeResults(coll.find({a: 1, b: 1}).sort({_id: 1}).toArray());
            const after = getStoppingConditionMetrics(db);
            assert.eq(
                after.hitStashSizeLimit,
                before.hitStashSizeLimit,
                "budget=0 must disable the cap",
            );
            assert.eq(results, baselineResults);
        });
    });
});
