/**
 * Ensure that the correct CBR mode is chosen given certain combinations of query knobs.
 *
 * @tags: [
 *   requires_fcv_90,
 * ]
 */

import {
    canonicalizePlan,
    getExecutionStats,
    getPlanStage,
    getPlanStages,
    getRejectedPlans,
    getWinningPlanFromExplain,
    isCollscan,
} from "jstests/libs/query/analyze_plan.js";

//TODO SERVER-130034 Re-design test relying on the old CE strategy.
jsTest.log.info(
    `Skipping ${jsTestName()}: The test is disabled since it uses outdated automatic strategy that is no longer supported.`,
);
quit();

const collName = jsTestName();
const collName1 = collName + "_ceModes";
const coll = db[collName];
const coll1 = db[collName1];
coll.drop();
coll1.drop();

// Insert such data that some queries will do well with an {a: 1} index while
// others with a {b: 1} index.
assert.commandWorked(
    coll.insertMany(
        Array.from({length: 3000}, (_, i) => {
            const doc = {a: 1, b: i, c: i % 7, x: i % 5, mixed: i};
            if (i % 9 === 0) {
                doc.missing_90_percent = i;
                doc.bool_field = true;
            }
            if (i % 9 !== 0) {
                doc.missing_10_percent = i;
                doc.bool_field = false;
            }
            return doc;
        }),
    ),
);
assert.commandWorked(
    coll.insertMany(
        Array.from({length: 3000}, (_, i) => {
            const doc = {a: i, b: 1, c: i % 3, x: i % 9};
            if (i % 9 === 0) {
                doc.missing_90_percent = i % 3;
            }
            if (i % 9 !== 0) {
                doc.missing_10_percent = i;
            }
            if (i % 2 === 0) {
                doc.mixed = "xyz";
            } else {
                doc.mixed = 3.14;
            }
            return doc;
        }),
    ),
);

coll.createIndexes([
    {a: 1},
    {b: 1},
    {c: 1, b: 1, a: 1},
    {a: 1, b: 1},
    {c: 1, a: 1},
    {missing_10_percent: 1},
    {missing_90_percent: 1},
    {mixed: 1},
    {bool_field: 1},
]);

assert.commandWorked(
    coll.runCommand({analyze: collName, statType: "histograms", key: "a", numberBuckets: 10}),
);
assert.commandWorked(
    coll.runCommand({analyze: collName, statType: "histograms", key: "b", numberBuckets: 10}),
);
assert.commandWorked(
    coll.runCommand({analyze: collName, statType: "histograms", key: "c", numberBuckets: 10}),
);
assert.commandWorked(
    coll.runCommand({
        analyze: collName,
        statType: "histograms",
        key: "missing_90_percent",
        numberBuckets: 10,
    }),
);
assert.commandWorked(
    coll.runCommand({
        analyze: collName,
        statType: "histograms",
        key: "missing_10_percent",
        numberBuckets: 10,
    }),
);
assert.commandWorked(
    coll.runCommand({analyze: collName, statType: "histograms", key: "mixed", numberBuckets: 10}),
);
assert.commandWorked(
    coll.runCommand({
        analyze: collName,
        statType: "histograms",
        key: "bool_field",
        numberBuckets: 10,
    }),
);

// Test queries
const queries = [
    {a: {$gt: 10}, b: {$eq: 99}},
    {a: {$in: [5, 1]}, b: {$in: [7, 99]}},
    {a: {$gt: 90}, b: {$eq: 99}, c: {$lt: 5}},
    /*
    The following query has 4 plans:
    1. Filter: a in (1,5) AND b in (7, 99)
       Or
       |  Ixscan: b: [99, inf]
       Ixscan: a: [10, 10], b: [MinKey, MaxKey]

    2. Filter: a in (1,5) AND b in (7, 99)
       Or
       |  Ixscan: b: [99, inf]
       Ixscan: a: [10, 10]

    3. Filter: a = 10 AND b > 99
       Or
       |  Ixscan: a: [1,1]U[5,5]
       Ixscan: b: [7,7]U[99,99]

    4. Filter: a = 10 AND b > 99
       Or
       |  Ixscan: a: [1,1] U [5,5] b: [MinKey, MaxKey]
       Ixscan: b: [7,7] U [99,99]

    In classic, plan 1 is the winner and in CBR, the winner is plan 2. In CBR we cost plans 1 and
    2 to have equal costs. In reality, plan 2 is better because it uses an index with a shorter key
    length, but multiplanning is unable to distinguish that because of it's early exit behavior. So
    asserting that CBR choose the same plan as classic won't always work because CBR's plan may be
    better. Therefore, instead of comparing plans the test compares the number of keys and documents
    scanned by a plan. CBR plans should scan no more than Classic plans.
    */
    // {
    //     $and: [{$or: [{a: 10}, {b: {$gt: 99}}]}, {$or: [{a: {$in: [5, 1]}}, {b: {$in: [7, 99]}}]}],
    // },
    {a: {$not: {$lt: 130}}},
    {missing_10_percent: {$exists: false}},
    {missing_10_percent: {$not: {$exists: false}}},
    {missing_90_percent: {$exists: false}},
    {missing_90_percent: {$not: {$exists: false}}},
    {a: {$not: {$lt: 130}}, b: 12, c: {$not: {$gt: 1200}}},
    {a: {$not: {$in: [[100, 101, 102]]}}},
    {$nor: [{$and: [{a: {$lt: 10}}, {b: {$gt: 19}}]}]},
    {$nor: [{$or: [{a: {$lt: 10}}, {b: {$gt: 19}}]}]},
    {$nor: [{b: {$ne: 3}}]},
    {$nor: [{a: {$ne: 1}}]},
    {$alwaysFalse: 1},
    {$alwaysTrue: 1},
    {a: {$in: []}},
    {a: {$all: []}},
    {a: {$gt: 10}, b: {$in: []}},
    {$nor: [{a: 1}]},
    {$nor: [{a: 1}, {b: {$gt: 1000}}]},
    {$and: [{$nor: [{a: 1}, {a: {$gt: 1000}}]}, {b: {$lt: 100}}]},
    {$and: [{$or: [{$nor: [{a: {$gt: 100}}, {b: {$gt: 50}}]}, {a: 1}]}, {b: {$lt: 100}}]},
    // This query has an empty result, thus should estimate as 0
    {$and: [{$or: [{a: 0}, {a: 1}]}, {$or: [{a: {$gt: 3}}, {a: {$lt: 0}}]}]},
    // ({a: 0} and {a: { $gt: 3}}) or ({a: 0} and {a: {$lt: 0}}) or
    // ({a: 1} and {a: { $gt: 3}}) or ({a: 1} and {a: {$lt: 0}})
    //=>
    // false OR false OR false OR false
    /*
      The below queries can be estimated well if the fields are indexed because then the planner
      intersects most intervals, and the reduced interval(s) can be estimated precisely.
      Without indexes the estimates can be very wrong - e.g. 2000 vs 0.
    */
    // This CNF query has an empty result, thus should estimate as 0
    {$and: [{$or: [{a: 0}, {a: 1}]}, {$or: [{a: {$gt: 3}}, {a: {$lt: 0}}]}]},
    // The same query in DNF
    {
        $or: [
            {$and: [{a: 0}, {a: {$gt: 3}}]},
            {$and: [{a: 0}, {a: {$lt: 0}}]},
            {$and: [{a: 1}, {a: {$gt: 3}}]},
            {$and: [{a: 1}, {a: {$lt: 0}}]},
        ],
    },
    // Same query shape, different constants, non-empty result
    {$and: [{$or: [{a: 1}, {a: 2}]}, {$or: [{a: {$gt: 3}}, {a: {$lt: 9}}]}]},

    // Predicates that cannot be estimated via a histogram
    {$and: [{a: 3}, {a: {$size: 9}}]},
    {$and: [{a: 3}, {b: {$size: 9}}]},
    // TODO SERVER-99759 uncomment this case
    // {mixed: {$type: 'int'}},
    {mixed: {$type: "string"}},
    {mixed: {$type: "double"}},
    {bool_field: true},
    {bool_field: false},
    // TODO SERVER-97790 Show estimates of SUBPLAN phases
    // {$or: [{a: 3}, {a: {$size: 9}}]},
    // {$or: [{a: 3}, {b: {$size: 9}}]},
];

queries.push({$or: [queries[0], queries[1]]});

function assertCbrExplain(plan, isSamplingCE = false) {
    assert(plan.hasOwnProperty("cardinalityEstimate"), plan);
    if (plan.stage === "EOF") {
        assert.eq(plan.cardinalityEstimate, 0, plan);
    } else {
        // One of the test queries produces a 0 estimate because it finds that the interval
        // intersection is empty, that's why we compare with '>='.
        assert.gte(plan.cardinalityEstimate, 0, plan);
    }
    assert(plan.hasOwnProperty("costEstimate"), plan);
    assert.gt(plan.costEstimate, 0, plan);
    if (isSamplingCE && plan.stage === "IXSCAN") {
        assert(
            plan.hasOwnProperty("indexSeekEstimate"),
            "IXSCAN stage must have indexSeekEstimate in sampling CE mode: " + tojson(plan),
        );
    }
    if (plan.hasOwnProperty("inputStage")) {
        assertCbrExplain(plan.inputStage, isSamplingCE);
    } else if (plan.hasOwnProperty("inputStages")) {
        plan.inputStages.forEach((p) => assertCbrExplain(p, isSamplingCE));
    } else {
        assert(
            plan.hasOwnProperty("numKeysEstimate") || plan.hasOwnProperty("numDocsEstimate"),
            plan,
        );
    }
}

function checkWinningPlan({query = {}, project = {}, order = {}}) {
    const isRootedOr = Object.keys(query).length == 1 && Object.keys(query)[0] === "$or";

    // Classic plan via multiplanning
    assert.commandWorked(db.adminCommand({setParameter: 1, featureFlagCostBasedRanker: false}));
    const e0 = coll.find(query, project).sort(order).explain("executionStats");
    const w0 = getWinningPlanFromExplain(e0);
    const r0 = getRejectedPlans(e0);

    // Classic plan via CBR
    assert.commandWorked(
        db.adminCommand({
            setParameter: 1,
            featureFlagCostBasedRanker: true,
            internalQueryPlanRanker: "costBased",
            internalQueryCBRCEMode: "samplingCE",
        }),
    );
    const e1 = coll.find(query, project).sort(order).explain("executionStats");
    const w1 = getWinningPlanFromExplain(e1);
    const r1 = getRejectedPlans(e1);

    if (!isRootedOr) {
        assertCbrExplain(w1);
        // Both explains must have the same number of rejected plans
        assert.eq(r0.length, r1.length, {r0: tojson(r0), r1: tojson(r1)});
    }
    r1.map((e) => assertCbrExplain(e));

    // The CBR-chosen winning plan is wrapped in a MultiPlanStage (with a single candidate,
    // namely the CBR winner) so we can reuse the classic multiplanner's code to:
    //
    //   1. Measure how many works() the CBR plan needs to reach a multiplanner exit
    //      condition (results limit / EOF / works limit), and
    //   2. Cache that plan together with the measured works value.
    //
    // This wrapping can introduce a small off-by-one difference in the "works" metric for
    // the winning plan in the specific case where the MultiPlan trial hits EOF:
    //
    //   * During the trial, the child plan reaches EOF once.
    //   * Later, when we call doWork() on the MultiPlanStage in normal execution, it first
    //     drains any buffered results and then calls work() on the child again, observing
    //     EOF a second time.
    //   * Both EOF probes increment the child plan's works counter, even though no extra
    //     keys or documents are examined.
    //
    // As a result, the CBR path can have exactly one more work() call than the pure plan without the
    // MultiPlan stage at its root. 'cbrWorksEpsilon' captures this off-by-one.
    // TODO SERVER-117425: Remove 'cbrWorksEpsilon' once we no longer do a second EOF probe.
    const cbrWorksEpsilon = 1;

    // Uncomment to enable more detailed logging to determine which query caused a failure
    if (
        e1.executionStats.totalKeysExamined > e0.executionStats.totalKeysExamined ||
        e1.executionStats.totalDocsExamined > e0.executionStats.totalDocsExamined
    ) {
        jsTest.log.info("CBR regression details", {query, project, order, e0, e1});
    }

    // if (e1.executionStats.executionStages.works > e0.executionStats.executionStages.works + cbrWorksEpsilon) {
    //     jsTestLog(`e0 ${tojson(e0)})`);
    //     jsTestLog(`e1 ${tojson(e1)})`);
    // }

    // CBR's plan must be no worse than the Classic plan

    assert(e1.executionStats.totalKeysExamined <= e0.executionStats.totalKeysExamined);
    assert(e1.executionStats.totalDocsExamined <= e0.executionStats.totalDocsExamined);
    // There are cases when a plan may scan twice fewer keys and documents, and still produce more
    // works because of e.g. a sort. Sort is usually an in-memory operation thus much faster than
    // I/O. "Works" do not reflect that, but is apparent from measurements.
    const worksFactor = getPlanStage(e1, "SORT") ? 1.1 : 1.0;
    assert(
        e1.executionStats.executionStages.works <=
            (e0.executionStats.executionStages.works + cbrWorksEpsilon) * worksFactor,
    );
}

function verifyCollectionCardinalityEstimate() {
    const card = 1234;
    coll.drop();
    assert.commandWorked(coll.insertMany(Array.from({length: card}, () => ({a: 1}))));
    assert.commandWorked(
        db.adminCommand({
            setParameter: 1,
            featureFlagCostBasedRanker: true,
            internalQueryPlanRanker: "mixed",
            internalQueryCBRCEMode: "samplingCE",
        }),
    );
    // This query should not have any predicates, as they are taken into account
    // by CE, and estimated cardinality will be less than the total.
    const e1 = coll.find({}).explain();
    const w1 = getWinningPlanFromExplain(e1);
    assert(isCollscan(db, w1));
    assertCbrExplain(w1);
    assert.eq(w1.cardinalityEstimate, card);
}

function verifyHeuristicEstimateSource() {
    coll.drop();
    // Use enough docs so that the heuristic estimate is strictly less than the
    // collection cardinality to ensure that the heuristic estimate will deterministically be used.
    assert.commandWorked(coll.insertMany(Array.from({length: 100}, (_, i) => ({a: i}))));
    assert.commandWorked(coll.createIndex({a: 1}));
    assert.commandWorked(
        db.adminCommand({
            setParameter: 1,
            featureFlagCostBasedRanker: true,
            internalQueryPlanRanker: "costBased",
            internalQueryCBRCEMode: "heuristicCE",
        }),
    );
    const e1 = coll.find({a: 1}).explain();
    const w1 = getWinningPlanFromExplain(e1);
    assertCbrExplain(w1);
    assert.eq(w1.estimatesMetadata.ceSource, "Heuristics", w1);
}

function verifySamplingCEIndexSeekEstimate() {
    coll.drop();
    const docs = [];
    for (let i = 0; i < 1000; i++) {
        docs.push({a: i, b: i % 10});
    }
    assert.commandWorked(coll.insertMany(docs));
    assert.commandWorked(coll.createIndex({a: 1}));
    assert.commandWorked(coll.createIndex({b: 1}));

    assert.commandWorked(
        db.adminCommand({
            setParameter: 1,
            featureFlagCostBasedRanker: true,
            internalQueryPlanRanker: "costBased",
            internalQueryCBRCEMode: "samplingCE",
        }),
    );

    // A query with a range predicate produces a FETCH + IXSCAN plan. Under sampling CE every
    // IXSCAN stage must expose indexSeekEstimate in explain output.
    const explain = coll.find({a: {$gt: 100}}).explain();
    const winningPlan = getWinningPlanFromExplain(explain);
    assertCbrExplain(winningPlan, true /* isSamplingCE */);
    getRejectedPlans(explain).forEach((p) => assertCbrExplain(p, true /* isSamplingCE */));

    // A point query also produces a single-seek IXSCAN; indexSeekEstimate should equal 1.
    const explainPoint = coll.find({a: 42}).hint({a: 1}).explain();
    const winningPoint = getWinningPlanFromExplain(explainPoint);
    assertCbrExplain(winningPoint, true /* isSamplingCE */);
    const ixscanPoint = getPlanStage(winningPoint, "IXSCAN");
    assert.eq(
        ixscanPoint.indexSeekEstimate,
        1,
        "Point query IXSCAN should have indexSeekEstimate = 1",
    );
}

function verifyFetchOverFetchDoesNotAssert() {
    coll.drop();
    assert.commandWorked(coll.insert({_id: 1}));
    assert.commandWorked(coll.createIndex({a: 1, "b.c": 1}));

    assert.commandWorked(
        db.adminCommand({
            setParameter: 1,
            featureFlagCostBasedRanker: true,
            internalQueryPlanRanker: "costBased",
            internalQueryCBRCEMode: "heuristicCE",
        }),
    );

    const explain = coll
        .find({a: 1, $or: [{a: 2}, {b: {$elemMatch: {$or: [{c: 4}, {c: 5}]}}}]})
        .explain();
    // At least one plan should contain a FETCH over FETCH stages and that should not raise an
    // assertion in FETCH's cardinality estimation.
    let foundFetchOverFetch = false;
    [getWinningPlanFromExplain(explain), ...getRejectedPlans(explain)].forEach((plan) => {
        const fetches = getPlanStages(plan, "FETCH");
        if (fetches.length > 1) {
            foundFetchOverFetch = true;
        }
    });
    assert.eq(foundFetchOverFetch, true);
}

try {
    for (const q of queries) {
        checkWinningPlan({query: q});
        // Test variants of each query with different combinations of projection and sort fields.
        // The tests permute which field is indexed, and whether the indexed fields are the same
        // or different ones.
        checkWinningPlan({query: q, project: {a: 1}});
        checkWinningPlan({query: q, project: {x: 1}});
        checkWinningPlan({query: q, project: {a: 1, _id: 0}});
        checkWinningPlan({query: q, project: {x: 1, _id: 0}});
        checkWinningPlan({query: q, project: {c: 0}});
        checkWinningPlan({query: q, project: {a: 1, b: 1}});
        checkWinningPlan({query: q, project: {a: 1, x: 1}});
        checkWinningPlan({query: q, project: {b: {$add: ["$a", 1]}}});
        checkWinningPlan({query: q, project: {a: 1}, order: {a: 1}});
        checkWinningPlan({query: q, project: {a: 1}, order: {b: 1}});
        checkWinningPlan({query: q, project: {x: 1}, order: {a: 1}});
        checkWinningPlan({query: q, project: {a: 1}, order: {x: 1}});
        checkWinningPlan({query: q, project: {x: 1}, order: {x: 1}});
        checkWinningPlan({query: q, project: {a: 1}, order: {b: -1, x: -1}});
        checkWinningPlan({query: q, project: {a: 1, b: 1}, order: {c: 1, b: 1, a: 1}});
    }

    verifyCollectionCardinalityEstimate();
    verifyHeuristicEstimateSource();
    verifySamplingCEIndexSeekEstimate();
    verifyFetchOverFetchDoesNotAssert();

    /**
     * Test strict and automatic CE modes.
     */

    // With strict mode Histogram CE without an applicable histogram should produce
    // an error. Automatic mode should result in heuristicCE or mixedCE.

    // TODO SERVER-97867: Since in mixed plan ranking mode we always fallback to heuristic CE,
    // it is not possible to ever fallback to multi-planning.

    assert.commandWorked(coll1.insertOne({a: 1}));

    assert.commandWorked(
        db.adminCommand({
            setParameter: 1,
            featureFlagCostBasedRanker: true,
            internalQueryPlanRanker: "costBased",
            internalQueryCBRCEMode: "histogramCE",
        }),
    );

    // Request histogam CE while the collection has no histogram
    assert.throwsWithCode(() => coll1.find({a: 1}).explain(), ErrorCodes.HistogramCEFailure);

    // Create a histogram on field "b".
    assert.commandWorked(coll1.runCommand({analyze: collName, statType: "histograms", key: "b"}));

    // Request histogam CE on a field that doesn't have a histogram
    assert.throwsWithCode(() => coll1.find({a: 1}).explain(), ErrorCodes.HistogramCEFailure);
    assert.throwsWithCode(
        () => coll1.find({$and: [{b: 1}, {a: 3}]}).explain(),
        ErrorCodes.HistogramCEFailure,
    );

    // $or cannot fail because QueryPlanner::planSubqueries() falls back to choosePlanWholeQuery()
    // when one of the subqueries could not be planned. In this way the CE error is masked.
    const orExpl = coll1.find({$or: [{b: 1}, {a: 3}]}).explain();
    assert(isCollscan(db, getWinningPlanFromExplain(orExpl)));

    // Histogram CE fails because of inestimable interval
    assert.throwsWithCode(
        () => coll1.find({b: {$gte: {foo: 1}}}).explain(),
        ErrorCodes.HistogramCEFailure,
    );
} finally {
    // Ensure that query knob doesn't leak into other testcases in the suite.
    assert.commandWorked(db.adminCommand({setParameter: 1, featureFlagCostBasedRanker: false}));
}
