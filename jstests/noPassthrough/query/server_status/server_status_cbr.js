/**
 * Tests the serverStatus and FTDC metrics for CBR (Cost-Based Ranking) plan selection.
 *
 * Verifies all query.cbr.* metrics under samplingCE mode.
 *
 * @tags: [requires_fcv_90]
 */

// TODO (SERVER-121763): Move all server status tests to noPassthroughWithMongod

import {verifyGetDiagnosticData} from "jstests/libs/ftdc.js";
import {
    assertNoRankerCall,
    assertOneRankerCall,
    getPlanRankerMetrics,
} from "jstests/libs/query/planning_metrics_utils.js";

function sumHistogramBucketCounts(histogram) {
    assert(
        Array.isArray(histogram) && histogram.length > 0,
        `histogram should have buckets. Got: ${tojson(histogram)}`,
    );
    let sum = 0;
    for (const bucket of histogram) {
        sum += bucket.count;
    }
    return sum;
}

const collName = jsTestName();
const dbName = jsTestName();

const conn = MongoRunner.runMongod({});
assert.neq(conn, null, "mongod failed to start");
const db = conn.getDB(dbName);
let coll = db.getCollection(collName);
coll.drop();

// Enable CBR with samplingCE mode. Set planRanker to "costBased" so CBRCEMode is used directly.
assert.commandWorked(
    db.adminCommand({
        setParameter: 1,
        featureFlagCostBasedRanker: true,
        internalQueryPlanRanker: "costBased",
        internalQueryCBRCEMode: "samplingCE",
        internalQuerySamplingBySequentialScan: true,
    }),
);

// Force the classic engine so CBR applies.
assert.commandWorked(
    db.adminCommand({setParameter: 1, internalQueryFrameworkControl: "forceClassicEngine"}),
);

// Insert enough documents for sampling to work.
const kNumDocs = 1000;
const docs = [];
for (let i = 0; i < kNumDocs; i++) {
    docs.push({a: i, b: i, c: i % 10});
}
assert.commandWorked(coll.insertMany(docs));

// Create two indexes to force multi-planning (CBR needs >= 2 candidate plans).
assert.commandWorked(coll.createIndex({a: 1}));
assert.commandWorked(coll.createIndex({b: 1}));

function getCBRMetrics() {
    return db.serverStatus().metrics.query.cbr;
}

function assertCBRCounterMetrics(cbrMetrics, expectedCount) {
    assert.eq(
        cbrMetrics.count,
        expectedCount,
        `cbr.count mismatch. Expected value: ${expectedCount} Current value: ${cbrMetrics.count}`,
    );
    if (expectedCount > 0) {
        assert.gt(cbrMetrics.micros, 0, `cbr.micros should be > 0:\n${cbrMetrics}`);
        assert.gt(cbrMetrics.samplingMicros, 0, "cbr.samplingMicros should be > 0:\n${cbrMetrics}");
        assert.gte(
            cbrMetrics.numPlans,
            expectedCount,
            "cbr.numPlans should be >= 1 per invocation:\n${cbrMetrics}",
        );
    } else {
        assert.eq(
            cbrMetrics.micros,
            0,
            `cbr.micros should be 0. Expected value: 0 Current value: ${cbrMetrics.micros}`,
        );
        assert.eq(
            cbrMetrics.samplingMicros,
            0,
            `cbr.samplingMicros should be 0. Expected value: 0 Current value: ${cbrMetrics.samplingMicros}`,
        );
        assert.eq(
            cbrMetrics.numPlans,
            0,
            `cbr.numPlans should be 0. Expected value: 0 Current value: ${cbrMetrics.numPlans}`,
        );
    }
}

function assertCBRHistogramMetrics(cbrMetrics, expectedCount) {
    const microsCount = sumHistogramBucketCounts(cbrMetrics.histograms.micros);
    const samplingMicrosCount = sumHistogramBucketCounts(cbrMetrics.histograms.samplingMicros);
    const numPlansCount = sumHistogramBucketCounts(cbrMetrics.histograms.numPlans);
    assert.eq(
        microsCount,
        expectedCount,
        `cbr.histograms.micros bucket count mismatch. Expected value: ${expectedCount} Current value: ${microsCount}\n${tojson(cbrMetrics.histograms)}`,
    );
    assert.eq(
        samplingMicrosCount,
        expectedCount,
        `cbr.histograms.samplingMicros bucket count mismatch. Expected value: ${expectedCount} Current value: ${samplingMicrosCount}\n${tojson(cbrMetrics.histograms)}`,
    );
    assert.eq(
        numPlansCount,
        expectedCount,
        `cbr.histograms.numPlans bucket count mismatch. Expected value: ${expectedCount} Current value: ${numPlansCount}\n${tojson(cbrMetrics.histograms)}`,
    );
}

// The adjacent plan cost ratio histograms record one observation per CBR ranking invocation that
// ranked at least two candidate plans all of which CBR could cost.
function assertAdjacentPlanCostRatioObservationCount(cbrMetrics, expectedCount) {
    for (const metric of ["averageAdjacentPlanCostRatio", "minimumAdjacentPlanCostRatio"]) {
        const histogram = cbrMetrics.histograms[metric];
        const actualCount = sumHistogramBucketCounts(histogram);
        assert.eq(actualCount, expectedCount, `${metric} observation count mismatch`, {histogram});
    }
}

function getMultiPlannerMetrics() {
    return db.serverStatus().metrics.query.multiPlanner;
}

function getPlanningMetrics() {
    return db.serverStatus().metrics.query.planning;
}

function assertMultiPlannerMetricsUnchanged(before, after) {
    assert.eq(
        before.classicCount,
        after.classicCount,
        `multiPlanner.classicCount should not have changed. Previous value: ${before.classicCount} Current value: ${after.classicCount}`,
    );
    assert.eq(
        before.choseWinningPlan,
        after.choseWinningPlan,
        `multiPlanner.choseWinningPlan should not have changed. Previous value: ${before.choseWinningPlan} Current value: ${after.choseWinningPlan}`,
    );
    // No multi-planner trials ran, so no works/time are attributed to CBR either.
    assert.eq(
        before.cbrChosenWorks,
        after.cbrChosenWorks,
        `multiPlanner.cbrChosenWorks should not have changed. Previous value: ${before.cbrChosenWorks} Current value: ${after.cbrChosenWorks}`,
    );
    assert.eq(
        before.cbrChosenMicros,
        after.cbrChosenMicros,
        `multiPlanner.cbrChosenMicros should not have changed. Previous value: ${before.cbrChosenMicros} Current value: ${after.cbrChosenMicros}`,
    );
}

// ======================
// samplingCE mode tests.
// ======================

const nonProductiveFilterWithMultipleSolutions = {nonexistentField: {$exists: true}, a: 1, b: 1};
const nonProductiveFilterWithSingleSolution = {nonexistentField: {$exists: true}};

// Verify all CBR metrics start at zero.
{
    const cbrMetrics = getCBRMetrics();
    assertCBRCounterMetrics(cbrMetrics, 0);
    assertCBRHistogramMetrics(cbrMetrics, 0);
    assert.eq(
        cbrMetrics.choseWinningPlan,
        0,
        `cbr.choseWinningPlan should start at 0. Expected value: 0 Current value: ${cbrMetrics.choseWinningPlan}`,
    );
    assert.eq(
        cbrMetrics.numPlansFailedCostEstimation,
        0,
        `cbr.numPlansFailedCostEstimation should start at 0. Expected value: 0 Current value: ${cbrMetrics.numPlansFailedCostEstimation}`,
    );
    assert.eq(
        cbrMetrics.numPlansTiedCostEstimation,
        0,
        `cbr.numPlansTiedCostEstimation should start at 0. Expected value: 0 Current value: ${cbrMetrics.numPlansTiedCostEstimation}`,
    );
    assertAdjacentPlanCostRatioObservationCount(cbrMetrics, 0);
}

// Run a query (via explain to avoid plan cache effects).
{
    const planningBefore = getPlanningMetrics();
    const mpBefore = getMultiPlannerMetrics();
    const rankerBefore = getPlanRankerMetrics(db);

    assert.commandWorked(coll.find(nonProductiveFilterWithMultipleSolutions).explain());
    const planningAfter = getPlanningMetrics();
    const rankerAfter = getPlanRankerMetrics(db);

    const cbrMetrics = getCBRMetrics();
    assertCBRCounterMetrics(cbrMetrics, 1);
    assertCBRHistogramMetrics(cbrMetrics, 1);
    assertAdjacentPlanCostRatioObservationCount(cbrMetrics, 1);

    assert.eq(
        cbrMetrics.choseWinningPlan,
        1,
        `cbr.choseWinningPlan should be 1 after first CBR invocation. Expected value: 1 Current value: ${cbrMetrics.choseWinningPlan}`,
    );

    assert.eq(
        planningAfter.invocationCount,
        planningBefore.invocationCount + 1,
        `planning.invocationCount should increase by 1 after first CBR explain. Previous value: ${planningBefore.invocationCount} Current value: ${planningAfter.invocationCount}`,
    );

    // In samplingCE mode, no MultiPlanStage is used, so multiplanner metrics stay unchanged.
    assertMultiPlannerMetricsUnchanged(mpBefore, getMultiPlannerMetrics());

    assertOneRankerCall(rankerBefore, rankerAfter);
}

// Run a second query to verify metrics accumulate.
{
    const planningBefore = getPlanningMetrics();
    const mpBefore = getMultiPlannerMetrics();
    const rankerBefore = getPlanRankerMetrics(db);

    assert.commandWorked(coll.find(nonProductiveFilterWithMultipleSolutions).explain());
    const planningAfter = getPlanningMetrics();
    const rankerAfter = getPlanRankerMetrics(db);

    const cbrMetrics = getCBRMetrics();
    assertCBRCounterMetrics(cbrMetrics, 2);
    assertCBRHistogramMetrics(cbrMetrics, 2);
    assertAdjacentPlanCostRatioObservationCount(cbrMetrics, 2);

    assert.eq(
        cbrMetrics.choseWinningPlan,
        2,
        `cbr.choseWinningPlan should be 2 after second CBR invocation. Expected value: 2 Current value: ${cbrMetrics.choseWinningPlan}`,
    );

    assert.eq(
        planningAfter.invocationCount,
        planningBefore.invocationCount + 1,
        `planning.invocationCount should increase by 1 after second CBR explain. Previous value: ${planningBefore.invocationCount} Current value: ${planningAfter.invocationCount}`,
    );

    assertMultiPlannerMetricsUnchanged(mpBefore, getMultiPlannerMetrics());
    assertOneRankerCall(rankerBefore, rankerAfter);
}

// Run non-explain queries to populate the plan cache, then verify that cached execution does NOT increment CBR or multiplanner metrics.
{
    coll.getPlanCache().clear();

    // First execution: creates inactive cache entry.
    coll.find(nonProductiveFilterWithMultipleSolutions).toArray();

    const cbrAfterFirst = getCBRMetrics();
    assert.eq(
        cbrAfterFirst.count,
        3,
        `cbr.count should be 3 after third invocation. Expected value: 3 Current value: ${cbrAfterFirst.count}`,
    );

    // Second execution: will activate cache entry for next run.
    coll.find(nonProductiveFilterWithMultipleSolutions).toArray();
    const cbrAfterSecond = getCBRMetrics();
    assert.eq(
        4,
        cbrAfterSecond.count,
        `cbr.count should increase by 1 after second execution. Previous value: ${cbrAfterFirst.count} Current value: ${cbrAfterSecond.count}`,
    );
    // Both previous executions ranked multiple costed plans, so each recorded one observation.
    assertAdjacentPlanCostRatioObservationCount(cbrAfterSecond, 4);

    // Third execution: uses the active cache entry. Neither CBR nor multiplanner should run.
    const mpAfterSecond = getMultiPlannerMetrics();
    const planningBeforeThird = getPlanningMetrics();
    const rankerBeforeThird = getPlanRankerMetrics(db);
    coll.find(nonProductiveFilterWithMultipleSolutions).toArray();
    const planningAfterThird = getPlanningMetrics();
    const cbrAfterThird = getCBRMetrics();
    const rankerAfterThird = getPlanRankerMetrics(db);

    assert.eq(
        4,
        cbrAfterThird.count,
        `cbr.count should not change on cached plan execution. Previous value: ${cbrAfterSecond.count} Current value: ${cbrAfterThird.count}`,
    );
    assert.eq(
        planningAfterThird.invocationCount,
        planningBeforeThird.invocationCount,
        `planning.invocationCount should not change on cached plan execution. Previous value: ${planningBeforeThird.invocationCount} Current value: ${planningAfterThird.invocationCount}`,
    );
    assertAdjacentPlanCostRatioObservationCount(cbrAfterThird, 4);

    assertMultiPlannerMetricsUnchanged(mpAfterSecond, getMultiPlannerMetrics());
    assertNoRankerCall(rankerBeforeThird, rankerAfterThird);
}

// Test: numPlansTiedCostEstimation increments when two plans tie in cost.
{
    coll.getPlanCache().clear();

    // Check that numPlansTiedCostEstimation is not incremented when there were no ties.
    let cbrBefore = getCBRMetrics();
    const rankerBeforeSingle = getPlanRankerMetrics(db);
    assert.commandWorked(coll.find(nonProductiveFilterWithSingleSolution).explain());
    let cbrAfter = getCBRMetrics();
    const rankerAfterSingle = getPlanRankerMetrics(db);
    // A sole solution is not ranked even when explain costs it, so the ranker is not invoked.
    assertNoRankerCall(rankerBeforeSingle, rankerAfterSingle);

    assert.eq(
        cbrAfter.numPlansTiedCostEstimation,
        cbrBefore.numPlansTiedCostEstimation,
        `cbr.numPlansTiedCostEstimation should not be incremented when no plans tied for cost. Expected value: ${cbrBefore.numPlansTiedCostEstimation}, Current value: ${cbrAfter.numPlansTiedCostEstimation}`,
    );
    // A single-candidate invocation is not eligible for the ratio histogram.
    assertAdjacentPlanCostRatioObservationCount(cbrAfter, 4);

    // Check that numPlansTiedCostEstimation is incremented when there is a tie.
    cbrBefore = getCBRMetrics();
    const rankerBeforeTied = getPlanRankerMetrics(db);
    // A filter on fields with identical values in the collection will yield the same estimate for each plan with sequential sampling.
    const tiedFilter = {a: 1, b: 1};
    assert.commandWorked(coll.find(tiedFilter).explain());

    cbrAfter = getCBRMetrics();
    const rankerAfterTied = getPlanRankerMetrics(db);
    assertOneRankerCall(rankerBeforeTied, rankerAfterTied);
    assert.eq(
        cbrAfter.numPlansTiedCostEstimation,
        cbrBefore.numPlansTiedCostEstimation + 1,
        `cbr.numPlansTiedCostEstimation should increment by 1 when plans tie. Previous value: ${cbrBefore.numPlansTiedCostEstimation} Current value: ${cbrAfter.numPlansTiedCostEstimation}`,
    );
    // This invocation ranked multiple costed plans, so it contributed one observation, and the tied
    // plans are the closest pair: their ratio is 1, which is the first bucket.
    assertAdjacentPlanCostRatioObservationCount(cbrAfter, 5);
    assert.eq(
        cbrAfter.histograms.minimumAdjacentPlanCostRatio[0].count,
        cbrBefore.histograms.minimumAdjacentPlanCostRatio[0].count + 1,
        "the minimum ratio of tied costs should land in the first bucket",
        {
            before: cbrBefore.histograms.minimumAdjacentPlanCostRatio,
            after: cbrAfter.histograms.minimumAdjacentPlanCostRatio,
        },
    );
    // Both observations come from the same single ratio of 1, so the average lands in the
    // same bucket as the minimum.
    assert.eq(
        cbrAfter.histograms.averageAdjacentPlanCostRatio[0].count,
        cbrBefore.histograms.averageAdjacentPlanCostRatio[0].count + 1,
        "the average ratio of tied costs should also land in the first bucket",
        {
            before: cbrBefore.histograms.averageAdjacentPlanCostRatio,
            after: cbrAfter.histograms.averageAdjacentPlanCostRatio,
        },
    );
}

// Test: CBR metrics are available in FTDC
{
    const expectedCount = Number(getCBRMetrics().count);
    // The ratio histogram is not one-per-invocation: invocations with fewer than two costed
    // candidates contribute nothing, so compare FTDC against what the server has reported.
    const expectedRatioCount = sumHistogramBucketCounts(
        getCBRMetrics().histograms.averageAdjacentPlanCostRatio,
    );

    assert.soon(
        () => {
            // Verify FTDC includes CBR metrics.
            const cbrMetricsFtdc = verifyGetDiagnosticData(conn.getDB("admin")).serverStatus.metrics
                .query.cbr;

            if (cbrMetricsFtdc.count != expectedCount) {
                // This is an indication we haven't retrieved the expected serverStatus metrics yet.
                return false;
            }

            try {
                assertCBRCounterMetrics(cbrMetricsFtdc, expectedCount);
                assertCBRHistogramMetrics(cbrMetricsFtdc, expectedCount);
                assertAdjacentPlanCostRatioObservationCount(cbrMetricsFtdc, expectedRatioCount);
            } catch (e) {
                // All counters are updated individually, so it is possible that classicCount is updated, but histograms are not.
                return false;
            }
            return true;
        },
        () =>
            "FTDC output should eventually reflect observed serverStatus metrics. Current FTDC: " +
            tojson(verifyGetDiagnosticData(conn.getDB("admin")).serverStatus.metrics.query.cbr),
    );
}

MongoRunner.stopMongod(conn);
