/**
 * Test the costs of individual plan stages. Rather than test the
 * absolute costs, which may change on recalibration, we rather assert
 * on the general principles that should always hold.
 *
 * @tags: [
 *   requires_fcv_90,
 * ]
 */

import {
    getPlanStage,
    getRejectedPlans,
    getWinningPlanFromExplain,
} from "jstests/libs/query/analyze_plan.js";
import {isPlanCosted} from "jstests/libs/query/cbr_utils.js";
import {checkSbeFullyEnabled} from "jstests/libs/query/sbe_util.js";

// SBE explain does not report CBR estimates for the winning plan, which this test asserts on.
// TODO SERVER-137714: Remove this early exit once legacy SBE explain reports these estimates.
if (checkSbeFullyEnabled(db)) {
    jsTestLog(`Skipping ${jsTestName()}: SBE explain lacks CBR estimates for the winning plan`);
    quit();
}

const collName = jsTestName();
const coll = db[collName];

coll.drop();
let docs = [];
for (let i = 0; i < 5000; i++) {
    docs.push({a: i, a_multikey: [i], b: i});
}

coll.insert(docs);
coll.createIndex({a: 1});
coll.createIndex({a_multikey: 1});
coll.createIndex({b: 1});
coll.createIndex({a: 1, b: 1});
coll.createIndex({b: 1, a: 1});
for (let fieldName of ["a", "a_multikey", "b", "c", "d", "e"]) {
    db.coll.runCommand({analyze: collName, statType: "histograms", key: fieldName});
}

const collOneRowName = collName + "_one_row";
const collOneRow = db[collOneRowName];
collOneRow.insert({a: 1, b: 1});
collOneRow.runCommand({analyze: collOneRowName, statType: "histograms", key: "a"});
collOneRow.createIndex({a: 1});

const collZeroRowsName = collName + "_zero_rows";
const collZeroRows = db[collZeroRowsName];
collZeroRows.createIndex({a: 1});
collZeroRows.runCommand({analyze: collZeroRows, statType: "histograms", key: "a"});

// Collection used to test NDV-based seek estimation for skip-scan index scans.
// field 'unique' has 2000 distinct values; 'binary' has 2 values (0 or 1, half each).
const collSkipScanName = collName + "_skip_scan";
const collSkipScan = db[collSkipScanName];
collSkipScan.drop();
{
    const docs = [];
    for (let i = 0; i < 2000; i++) {
        docs.push({unique: i, binary: i % 2});
    }
    collSkipScan.insert(docs);
    collSkipScan.createIndex({unique: 1, binary: 1});
    collSkipScan.createIndex({binary: 1});
}

/**
 * Extracts the complete cost of the winning plan
 */
function planCost(cursor) {
    const explain = cursor.explain();
    const winningPlan = getWinningPlanFromExplain(explain);
    return winningPlan.costEstimate;
}

/**
 * Asserts that no plan for 'cursor' carries a cost.
 */
function assertNoPlanCosted(cursor) {
    const explain = cursor.explain();
    [getWinningPlanFromExplain(explain), ...getRejectedPlans(explain)].forEach((plan) => {
        assert(!isPlanCosted(plan), "expected the plan to not be costed", {plan});
    });
}

/**
 * Extract the cost of the top stage only (minus its inputs)
 */
function rootStageCost(cursor) {
    const explain = cursor.explain();
    const winningPlan = getWinningPlanFromExplain(explain);

    if (winningPlan.inputStage) {
        const rootStageCost = winningPlan.costEstimate - winningPlan.inputStage.costEstimate;
        if (winningPlan.cardinalityEstimate > 0) {
            assert.gt(
                rootStageCost,
                0,
                "root stage cost is expected to be greater than the inputStage cost",
            );
        }
        return rootStageCost;
    } else {
        return winningPlan.costEstimate;
    }
}

/**
 * Extract the cost of the input stage only.
 */
function inputStageCost(cursor) {
    return planCost(cursor) - rootStageCost(cursor);
}

/**
 * Extract the cost of the IXSCAN stage out of the explain().
 */
function ixscanCost({predicate, hint}) {
    assert(hint !== null);
    const explain = coll.find(predicate).hint(hint).explain();
    const ixScan = getPlanStage(explain, "IXSCAN");
    assert.isnull(ixScan.inputStage);
    return ixScan.costEstimate;
}

function runTest(planRankerMode) {
    if (planRankerMode === "multiPlanning") {
        assert.commandWorked(db.adminCommand({setParameter: 1, featureFlagCostBasedRanker: false}));
    } else {
        assert.commandWorked(
            db.adminCommand({
                setParameter: 1,
                featureFlagCostBasedRanker: true,
                internalQueryPlanRanker: "costBased",
                internalQueryCBRCEMode: planRankerMode,
            }),
        );
    }
    /*
     * Cost of COLLSCAN
     */

    // COLLSCAN cost for an empty collection should be small.
    assert.lt(rootStageCost(collZeroRows.find().hint({$natural: 1})), 0.0001);

    // COLLSCAN cost is dependent on input collection size.
    assert.gt(
        rootStageCost(coll.find().hint({$natural: 1})),
        rootStageCost(collOneRow.find().hint({$natural: 1})),
    );

    // COLLSCAN cost should be smaller if no filter.
    assert.lt(
        rootStageCost(coll.find().hint({$natural: 1})),
        rootStageCost(coll.find({a: 1}).hint({$natural: 1})),
    );

    // COLLSCAN cost is dependent on the number of predicates.
    assert.gt(
        rootStageCost(coll.find({a: 1, b: 1, c: 1, d: 1, e: 1}).hint({$natural: 1})),
        rootStageCost(coll.find({a: 1}).hint({$natural: 1})),
    );

    // COLLSCAN cost is not dependent on the selectivity of the predicate
    assert.eq(
        rootStageCost(coll.find({a: {$gt: 1}}).hint({$natural: 1})),
        rootStageCost(coll.find({a: {$gt: 1000}}).hint({$natural: 1})),
    );

    // With this collection, the COLLSCAN stage alone is more expensive than just the IXSCAN stage alone (without the
    // FETCH).
    assert.lt(
        rootStageCost(coll.find().hint({$natural: 1})),
        ixscanCost({predicate: {}, hint: {a: 1}}),
    );

    // The complete COLLSCAN plan is less expensive than the complete IXCAN plan.
    assert.lt(planCost(coll.find().hint({$natural: 1})), planCost(coll.find().hint({a: 1})));

    /*
     * Cost of IXSCAN
     */

    // Some cost assertions require actual, non-heuristic cardinality estimates
    if (planRankerMode !== "heuristicCE") {
        // IXSCAN cost for an interval containing one document should be small.
        assert.between(0.0, ixscanCost({predicate: {a: {$lte: 0}}, hint: {a: 1}}), 0.005);

        // IXSCAN cost for an interval containing all documents should be the
        // same as IXSCAN over the entire index.
        assert.eq(
            ixscanCost({predicate: {}, hint: {a: 1}}),
            ixscanCost({predicate: {a: {$gte: 0}}, hint: {a: 1}}),
        );

        // IXSCAN over 1/2 of the documents should have cost ~ 1/2 of the full IXSCAN.
        assert.between(
            1.8,
            ixscanCost({predicate: {}, hint: {a: 1}}) /
                ixscanCost({predicate: {a: {$gte: coll.count() / 2}}, hint: {a: 1}}),
            2.2,
        );

        // IXSCAN a wider interval should have greater cost.
        assert.lt(
            ixscanCost({predicate: {a: {$lt: 100}}, hint: {a: 1}}),
            ixscanCost({predicate: {a: {$lt: 1000}}, hint: {a: 1}}),
        );

        if (planRankerMode == "samplingCE") {
            // An IXSCAN over an interval containing no documents is estimated to scan zero keys and that is
            // considered non estimable under sampling.
            assertNoPlanCosted(coll.find({a: {$lt: 0}}).hint({a: 1}));

            // IXSCAN of same number of keys over multiple intervals will estimate a higher than
            // expected cost; estimation of seeks doesn't predict that contiguous intervals will be
            // provided.
            assert.lt(
                ixscanCost({predicate: {a: {$lte: 3}}, hint: {a: 1}}),
                ixscanCost({predicate: {$or: [{a: 0}, {a: 1}, {a: 2}, {a: 3}]}, hint: {a: 1}}),
            );

            // IXSCAN of same number of keys over multiple non-consecutive intervals will *correctly*
            // estimate a higher cost than one interval.
            assert.lt(
                ixscanCost({predicate: {a: {$lte: 3}}, hint: {a: 1}}),
                ixscanCost({predicate: {$or: [{a: 0}, {a: 2}, {a: 4}, {a: 6}]}, hint: {a: 1}}),
            );
        } else {
            // The CE for an IXSCAN over an interval containing no documents is approximate-source
            // zero, which clampZeroEstimates clamps to 1 rather than collapsing to zero.
            const ixScan = getPlanStage(
                coll
                    .find({a: {$lt: 0}})
                    .hint({a: 1})
                    .explain(),
                "IXSCAN",
            );
            assert.eq(1, ixScan.cardinalityEstimate, "expected a clamped IXSCAN estimate", {
                ixScan,
            });

            // IXSCAN of same number of keys over one or more than one interval should have similar
            // cost.
            assert.close(
                ixscanCost({predicate: {a: {$lte: 3}}, hint: {a: 1}}),
                ixscanCost({predicate: {$or: [{a: 0}, {a: 1}, {a: 2}, {a: 3}]}, hint: {a: 1}}),
            );
        }

        // IXSCAN over $or should have similar cost as an IXSCAN over an equivalent $in.
        assert.close(
            ixscanCost({predicate: {$or: [{a: 0}, {a: 1}, {a: 2}, {a: 3}]}, hint: {a: 1}}),
            ixscanCost({predicate: {a: {$in: [0, 1, 2, 3]}}, hint: {a: 1}}),
        );
    }

    // IXSCAN with equivalent predicates should have the same cost.
    assert.eq(
        ixscanCost({predicate: {a: {$lt: 1}}, hint: {a: 1}}),
        ixscanCost({predicate: {a: {$lt: 1, $gte: 0}}, hint: {a: 1}}),
    );

    // IXSCAN over shorter index should cost less than one over longer index.
    assert.lt(
        ixscanCost({predicate: {a: {$lt: 500}}, hint: {a: 1}}),
        ixscanCost({predicate: {a: {$lt: 500}}, hint: {a: 1, b: 1}}),
    );

    // IXSCAN over a multikey index should be more expensive than an IXSCAN over a non-multikey
    // index.
    // TODO(SERVER-100828): assert.lt(ixscanCost({predicate: {a: {$lt: 500}}, hint: {a: 1}}),
    //           ixscanCost({predicate: {a_multikey: {$lt: 500}}, hint: {a_multikey: 1}}));

    // TODO(SERVER-100828): assert.lt(ixscanCost({predicate: {a: 1}, hint: {a: 1}}),
    //          ixscanCost({predicate: {a_multikey: 1}, hint: {a_multikey: 1}}));

    // IXSCAN with a single seek should have a lower cost than an index scan with skips.
    // Use a predicate that actually matches (in the dataset a == b == i, so a=5 AND b>4 matches
    // one document, i=5) to avoid the 1.0 inflation that kicks in for zero CEs.
    const predicateOverAandB = {a: 5, b: {$gt: 4}};
    assert.lt(
        ixscanCost({predicate: predicateOverAandB, hint: {a: 1, b: 1}}),
        ixscanCost({predicate: predicateOverAandB, hint: {b: 1, a: 1}}),
    );

    if (planRankerMode === "samplingCE") {
        // Specifically validate that NDV-based seek count estimation produces correct plan
        // selection for skip-scan patterns.

        {
            const skipScanExplain = collSkipScan.find({unique: {$gte: 0}, binary: 1}).explain();
            const skipScanWinningPlan = getWinningPlanFromExplain(skipScanExplain);
            const winningIxScan = getPlanStage(skipScanWinningPlan, "IXSCAN");
            assert.eq(
                winningIxScan.indexName,
                "binary_1",
                "CBR should prefer {binary:1} over skip-scan {unique:1,binary:1}",
            );
        }
        {
            // This test fails with the equality-prefix heuristic.
            //
            // With the equality-prefix heuristic:
            //
            // {unique:1, binary:1} estimates
            //  * numKeys ~1200
            //  * cardinality ~600
            //
            // and {binary:1}
            //  * numKeys ~1000
            //  * cardinality ~1000
            //
            // And the heuristic wrongly prefers the skip-scan, as the lower cardinality leads
            // to a lower overall plan cost (including a FETCH).
            //
            // With NDV-based seek estimation, the skip-scan must seek ~NDV(unique<=1200)=1200 times,
            // making it more expensive than a single-seek scan over {binary:1}.
            const skipScanExplain = collSkipScan.find({unique: {$lte: 1200}, binary: 1}).explain();
            const skipScanWinningPlan = getWinningPlanFromExplain(skipScanExplain);
            const winningIxScan = getPlanStage(skipScanWinningPlan, "IXSCAN");
            assert.eq(
                winningIxScan.indexName,
                "binary_1",
                "CBR with NDV based seek estimation should prefer {binary:1} over skip-scan {unique:1,binary:1}",
            );
        }

        // Verify that indexSeekEstimate is present in explain for IXSCAN stages. It is only
        // populated in sampling CE mode.
        {
            // A point query uses a single seek, so indexSeekEstimate should be 1.
            const explainPoint = coll.find({a: 1}).hint({a: 1}).explain();
            const ixscanPoint = getPlanStage(explainPoint, "IXSCAN");
            assert(
                ixscanPoint.hasOwnProperty("indexSeekEstimate"),
                "IXSCAN should have indexSeekEstimate in sampling CE mode: " + tojson(ixscanPoint),
            );
            assert.eq(
                ixscanPoint.indexSeekEstimate,
                1,
                "Point query should require exactly 1 seek",
            );

            // A skip-scan over {unique:1, binary:1} with a range on 'unique' requires seeking
            // for each distinct value of 'unique', so indexSeekEstimate should be >> 1.
            const explainSkipScan = collSkipScan
                .find({unique: {$gte: 0}, binary: 1})
                .hint({unique: 1, binary: 1})
                .explain();
            const ixscanSkipScan = getPlanStage(explainSkipScan, "IXSCAN");
            assert(
                ixscanSkipScan.hasOwnProperty("indexSeekEstimate"),
                "Skip-scan IXSCAN should have indexSeekEstimate in sampling CE mode: " +
                    tojson(ixscanSkipScan),
            );
            assert.gt(
                ixscanSkipScan.indexSeekEstimate,
                1,
                "Skip-scan should require multiple seeks: " + tojson(ixscanSkipScan),
            );
        }
    }

    // IXSCAN over an index that matches all predicates should produce a lower-cost
    // plan than any of the alternatives.
    assert.lt(
        planCost(coll.find(predicateOverAandB).hint({a: 1, b: 1})),
        planCost(coll.find(predicateOverAandB).hint({a: 1})),
    );
    assert.lt(
        planCost(coll.find(predicateOverAandB).hint({a: 1, b: 1})),
        planCost(coll.find(predicateOverAandB).hint({b: 1})),
    );

    /*
     * Cost of FETCH
     */

    if (planRankerMode !== "heuristicCE") {
        if (planRankerMode === "samplingCE") {
            // Under sampling, a plan with an index scan estimated to scan zero keys is non-estimable.
            assertNoPlanCosted(coll.find({a: -1}).hint({a: 1}));
        }

        // FETCH cost should be small if there is one document to fetch.
        assert.lt(rootStageCost(coll.find({a: 1}).hint({a: 1})), 0.01);

        // FETCH cost should be somewhat roughly proportional to the number of input rows.
        assert.close(
            rootStageCost(coll.find({a: {$lt: coll.count() / 10}}).hint({a: 1})) /
                rootStageCost(coll.find({a: {$lt: coll.count() / 100}}).hint({a: 1})),
            10,
            "FETCH cost ratio for 10x input should be close to 10",
            2 /* significant figures */,
        );

        // FETCH cost should be the approximately the same with or without a residual predicate.
        assert.lt(
            rootStageCost(coll.find({a: 1, b: 1}).hint({a: 1})) -
                rootStageCost(coll.find({a: 1}).hint({a: 1})),
            0.01,
        );
    }

    // FETCH cost should depend on the number of residual predicates.
    assert.lt(
        rootStageCost(coll.find({a: 1, b: 1}).hint({a: 1})),
        rootStageCost(coll.find({a: 1, b: 1, c: 1, d: 1}).hint({a: 1})),
    );

    // FETCH cost should be the same regardless of the selectivity of the residual predicate.
    assert.eq(
        rootStageCost(coll.find({b: 0}).hint({a: 1})),
        rootStageCost(coll.find({b: 1}).hint({a: 1})),
    );

    /*
     * Cost of SORT
     */

    // Sorting 1 row has neligible cost.
    assert.lt(rootStageCost(collOneRow.find().sort({a: 1}).hint({$natural: 1})), 0.03);

    // Sorting 1 row has neligible cost.
    if (planRankerMode !== "heuristicCE") {
        assert.lt(rootStageCost(coll.find({a: 1}).sort({a: 1}).hint({$natural: 1})), 0.03);

        // Sorting 1000 rows has a greater cost than sorting 100, but not 100x.
        assert.lt(
            rootStageCost(
                coll
                    .find({a: {$lt: 1000}})
                    .sort({a: 1})
                    .hint({$natural: 1}),
            ) /
                rootStageCost(
                    coll
                        .find({a: {$lt: 100}})
                        .sort({a: 1})
                        .hint({$natural: 1}),
                ),
            15,
        );
    }

    // SORT over COLLSCAN and over IXSCAN should have the same cost.
    assert.close(
        rootStageCost(coll.find().sort({b: 1}).hint({$natural: 1})),
        rootStageCost(coll.find().sort({b: 1}).hint({a: 1})),
    );

    /*
     * Cost of SORT + $limit
     */

    // SORT with a small $limit should have a small cost
    assert.lt(rootStageCost(collOneRow.find().sort({a: 1}).limit(1).hint({$natural: 1})), 0.03);

    // Sorting more input documents is more expensive for the same limit.
    assert.lt(
        rootStageCost(collOneRow.find().sort({a: 1}).limit(1).hint({$natural: 1})),
        rootStageCost(coll.find().sort({a: 1}).limit(1).hint({$natural: 1})),
    );

    if (planRankerMode !== "heuristicCE") {
        // Exclude heuristicCE with which the predicates get the same CE.
        assert.lt(
            rootStageCost(
                coll
                    .find({a: {$lte: 100}})
                    .sort({a: 1})
                    .limit(10)
                    .hint({$natural: 1}),
            ),
            rootStageCost(
                coll
                    .find({a: {$lte: 1000}})
                    .sort({a: 1})
                    .limit(10)
                    .hint({$natural: 1}),
            ),
        );
    }

    // Sorting the same number of input documents is more expensive for larger limit.
    assert.lt(
        rootStageCost(coll.find().sort({a: 1}).limit(10).hint({$natural: 1})),
        rootStageCost(coll.find().sort({a: 1}).limit(100).hint({$natural: 1})),
    );

    // The cost for limit 1 and limit 2 is close for the same input size.
    assert.lt(
        rootStageCost(coll.find().sort({a: 1}).limit(2).hint({$natural: 1})) -
            rootStageCost(coll.find().sort({a: 1}).limit(1).hint({$natural: 1})),
        0.5,
    );

    /*
     * Cost of stand-alone LIMIT.
     */

    // Plan with limit(1) should have smaller cost than the same plan with limit(1000).
    assert.lt(
        planCost(coll.find().limit(1).hint({$natural: 1})),
        planCost(coll.find().limit(1000).hint({$natural: 1})),
    );

    // The cost of limit stage should depend on the limit itself, as long as it is smaller than the
    // cardinality of its child. LIMIT cost should not depend on the type of input (COLLSCAN vs.
    // FETCH + IXSCAN).
    assert.lt(
        rootStageCost(coll.find().limit(1).hint({$natural: 1})),
        rootStageCost(coll.find().limit(100).hint({$natural: 1})),
    );
    assert.lt(
        rootStageCost(coll.find().limit(1).hint({a: 1})),
        rootStageCost(coll.find().limit(100).hint({a: 1})),
    );

    assert.lt(
        inputStageCost(coll.find().limit(1).hint({$natural: 1})),
        inputStageCost(coll.find().limit(100).hint({$natural: 1})),
    );

    assert.lt(
        inputStageCost(
            coll
                .find({a: {$gt: 100}})
                .limit(1)
                .hint({a: 1}),
        ),
        inputStageCost(
            coll
                .find({a: {$gt: 100}})
                .limit(100)
                .hint({a: 1}),
        ),
    );

    assert.close(
        rootStageCost(coll.find().limit(1).hint({$natural: 1})),
        rootStageCost(collOneRow.find().limit(1).hint({$natural: 1})),
    );
    assert.close(
        rootStageCost(coll.find().limit(1).hint({a: 1})),
        rootStageCost(collOneRow.find().limit(1).hint({a: 1})),
    );
    assert.close(
        rootStageCost(coll.find().limit(1).hint({$natural: 1})),
        rootStageCost(coll.find().limit(1).hint({a: 1})),
    );

    // The cost of limit stage is capped by the input cardinality.
    assert.eq(
        rootStageCost(collOneRow.find().limit(1).hint({$natural: 1})),
        rootStageCost(collOneRow.find().limit(10).hint({$natural: 1})),
    );

    // LIMIT 0 is equivalent to no limit and should be optimized away to not appear in the plan at
    // all
    assert.eq(
        planCost(coll.find().hint({$natural: 1})),
        planCost(coll.find().limit(0).hint({$natural: 1})),
    );
    assert.eq(planCost(coll.find().hint({a: 1})), planCost(coll.find().limit(0).hint({a: 1})));

    /*
     * Cost of stand-alone SKIP.
     */

    // Skipping documents seems to be slightly more expensive than passing them to the parent stage.
    // Plan with skip(1) should have lower cost than the same plan with skip(1000).
    assert.lt(
        planCost(coll.find().skip(1).hint({$natural: 1})),
        planCost(coll.find().skip(1000).hint({$natural: 1})),
    );

    // Costs of SKIP stage with skip parameter larger than the input size are the same.
    assert.eq(
        rootStageCost(coll.find().skip(5000).hint({$natural: 1})),
        rootStageCost(coll.find().skip(10000).hint({$natural: 1})),
    );
    assert.eq(
        rootStageCost(
            coll
                .find({a: {$lt: 1000}})
                .skip(2000)
                .hint({a: 1}),
        ),
        rootStageCost(
            coll
                .find({a: {$lt: 1000}})
                .skip(5000)
                .hint({a: 1}),
        ),
    );

    // In indexed plans without predicate the higher the skip parameter the lower the cost of the
    // root stage FETCH above the SKIP.
    assert.gt(
        rootStageCost(coll.find().skip(100).hint({a: 1})),
        rootStageCost(coll.find().skip(1000).hint({a: 1})),
    );

    // skip(0) is equivalent to no skip() and should be optimized away to not appear in the plan at
    // all.
    assert.eq(
        planCost(coll.find().hint({$natural: 1})),
        planCost(coll.find().skip(0).hint({$natural: 1})),
    );
    assert.eq(planCost(coll.find().hint({a: 1})), planCost(coll.find().skip(0).hint({a: 1})));

    /*
     * Cost of PROJECTION_COVERED and PROJECTION_SIMPLE
     */

    // Projections increase the cost of the plan.
    assert.gt(
        planCost(coll.find({}, {_id: 0}).hint({$natural: 1})),
        planCost(coll.find().hint({$natural: 1})),
    );
    assert.gt(planCost(coll.find({}, {_id: 0}).hint({a: 1})), planCost(coll.find().hint({a: 1})));

    // Projections over empty imputs have negligible cost.
    assert.lt(rootStageCost(collZeroRows.find({}, {_id: 0}).hint({$natural: 1})), 0.01);
    assert.lt(rootStageCost(collZeroRows.find({}, {_id: 0}).hint({a: 1})), 0.01);

    // Projections over more documents are more costly.
    assert.gt(
        rootStageCost(coll.find({}, {_id: 0}).hint({$natural: 1})),
        rootStageCost(collOneRow.find().hint({$natural: 1})),
    );
    assert.gt(
        rootStageCost(coll.find({}, {_id: 0}).hint({a: 1})),
        rootStageCost(collOneRow.find().hint({a: 1})),
    );

    // More projections are more costly.
    assert.gt(
        rootStageCost(coll.find({}, {a: 1, b: 1, c: 1}).hint({$natural: 1})),
        rootStageCost(collOneRow.find({}, {a: 1}).hint({$natural: 1})),
    );
}

for (const planRankerMode of ["samplingCE", "histogramCE", "heuristicCE"]) {
    try {
        assert.commandWorked(
            db.adminCommand({setParameter: 1, internalQuerySamplingBySequentialScan: true}),
        );
        assert.commandWorked(db.adminCommand({setParameter: 1, samplingConfidenceInterval: "99"}));
        assert.commandWorked(db.adminCommand({setParameter: 1, samplingMarginOfError: 1}));

        runTest(planRankerMode);
    } finally {
        // Make sure that we restore the defaults no matter what
        assert.commandWorked(db.adminCommand({setParameter: 1, featureFlagCostBasedRanker: false}));
        assert.commandWorked(
            db.adminCommand({setParameter: 1, internalQuerySamplingBySequentialScan: false}),
        );
        assert.commandWorked(db.adminCommand({setParameter: 1, samplingConfidenceInterval: "95"}));
        assert.commandWorked(db.adminCommand({setParameter: 1, samplingMarginOfError: 5}));
    }
}
