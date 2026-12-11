/**
 * Tests that cost-based ranker (CBR) metrics (e.g. planningTimeMicros,
 * cardinalityEstimationMethods) are collected in query stats.
 *
 * @tags: [
 *   requires_fcv_90,
 * ]
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {after, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {getPlanRankerConfig, setPlanRankerConfig} from "jstests/libs/query/cbr_utils.js";
import {
    getQueryPlannerMetrics,
    getQueryStats,
    resetQueryStatsStore,
} from "jstests/libs/query/query_stats_utils.js";
import {checkSbeFullyEnabled} from "jstests/libs/query/sbe_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

if (checkSbeFullyEnabled(null)) {
    jsTest.log.info(`Skipping ${jsTestName()} as SBE executor is not supported yet`);
    quit();
}

const dbName = jsTestName();
const collName = "testColl";
const mixedCollName = "mixedTestColl";
const multiSolnCollName = "multiSolnTestColl";

/**
 * Verifies that planningTimeMicros is present, in the correct location,
 * has positive values, and is less than total execution time.
 */
function validatePlanningTimeMicros(metrics) {
    const queryPlannerSection = getQueryPlannerMetrics(metrics);

    assert(
        queryPlannerSection.hasOwnProperty("planningTimeMicros"),
        `Expected planningTimeMicros in queryPlanner section: ${tojson(queryPlannerSection)}`,
    );

    const metric = queryPlannerSection.planningTimeMicros;

    assert.gt(metric.sum, 0, `planningTimeMicros.sum should be positive: ${tojson(metric)}`);
    assert.gt(metric.min, 0, `planningTimeMicros.min should be positive: ${tojson(metric)}`);
    assert.gt(metric.max, 0, `planningTimeMicros.max should be positive: ${tojson(metric)}`);

    const totalExecTime = Number(
        metrics.totalExecMicros?.sum || metrics.cursor?.firstResponseExecMicros?.sum || 0,
    );
    assert.gt(
        totalExecTime,
        0,
        `Expected totalExecMicros or cursor.firstResponseExecMicros to be present: ${tojson(metrics)}`,
    );
    assert.lt(
        Number(metric.sum),
        totalExecTime,
        `planningTimeMicros (${metric.sum}) should be < totalExecMicros (${totalExecTime})`,
    );
}

/**
 * Verifies that the plan selection strategy that chose the winning plan is reported with its
 * planning and execution time. 'expectedCounts' maps a strategy name to how many executions of the
 * shape it is expected to have selected a plan for; any other strategy must not be reported.
 */
function validatePlanSelectionStrategy(metrics, expectedCounts) {
    const queryPlannerSection = getQueryPlannerMetrics(metrics);
    assert(
        queryPlannerSection.hasOwnProperty("planSelectionStrategy"),
        "Expected planSelectionStrategy in queryPlanner section",
        {queryPlannerSection},
    );

    const strategies = queryPlannerSection.planSelectionStrategy;
    assert.docEq(
        Object.keys(strategies).sort(),
        Object.keys(expectedCounts).sort(),
        "Unexpected set of plan selection strategies",
        {strategies},
    );

    for (const [name, expectedCount] of Object.entries(expectedCounts)) {
        const strategy = strategies[name];
        assert.eq(
            Number(strategy.count),
            expectedCount,
            `Unexpected execution count for strategy '${name}'`,
            {strategy},
        );
        // Both aggregated metrics are always present; use them so they cannot silently go missing.
        assert.gte(
            Number(strategy.totalExecMicros.sum),
            0,
            `Expected non-negative totalExecMicros for strategy '${name}'`,
            {strategy},
        );
        assert.gte(
            Number(strategy.planningTimeMicros.sum),
            0,
            `Expected non-negative planningTimeMicros for strategy '${name}'`,
            {strategy},
        );
    }
}

/**
 * Runs the test suite against a specific topology.
 */
function runCBRMetricsTests(topologyName, setupFn, teardownFn) {
    describe(`CBR metrics in query stats (${topologyName})`, function () {
        let fixture;
        let conn;
        let testDB;
        let coll;
        let mixedColl;
        let multiSolnColl;
        let isSbeEnabled;

        before(function () {
            const setupRes = setupFn();
            fixture = setupRes.fixture;
            conn = setupRes.conn;
            testDB = setupRes.testDB;
            coll = testDB[collName];
            coll.drop();

            // TODO SERVER-117707 Remove once CBR enabled with SBE.
            isSbeEnabled = checkSbeFullyEnabled(testDB);

            // Insert documents and create indexes for multiplanning scenarios.
            for (let i = 0; i < 100; i++) {
                assert.commandWorked(coll.insert({a: i, b: i % 10, c: i % 5}));
            }
            assert.commandWorked(coll.createIndex({a: 1}));
            assert.commandWorked(coll.createIndex({b: 1}));
            assert.commandWorked(coll.createIndex({c: 1}));

            // Setup collection for mixed plan ranking tests (pattern from cbr_plan_cache.js).
            mixedColl = testDB[mixedCollName];
            mixedColl.drop();
            const docs = [];
            const kNumDocs = 15000;
            for (let i = 0; i < kNumDocs; i++) {
                docs.push({a: i, b: i});
            }
            docs.push({a: 7001, b: 7001, c: 1});
            docs.push({a: 8001, b: 8001, c: 1});
            assert.commandWorked(mixedColl.insertMany(docs));
            assert.commandWorked(mixedColl.createIndexes([{a: 1}, {b: 1}]));

            // Setup collection for testing CBR metrics when CBR returns multiple solutions.
            // A sparse index is unsupported by CBR's cardinality estimator, so a plan using
            // the sparse index will be inestimable. We add a regular index that
            // is estimable so the planner will return >1 accepted solutions.
            multiSolnColl = testDB[multiSolnCollName];
            multiSolnColl.drop();
            const multiSolnDocs = [];
            for (let i = 0; i < 200; i++) {
                multiSolnDocs.push({d: i, e: i % 20});
            }
            assert.commandWorked(multiSolnColl.insertMany(multiSolnDocs));
            assert.commandWorked(multiSolnColl.createIndex({d: 1}));
            assert.commandWorked(multiSolnColl.createIndex({e: 1}, {sparse: true}));
        });

        after(function () {
            if (fixture) {
                teardownFn(fixture);
            }
        });

        beforeEach(function () {
            resetQueryStatsStore(conn, "1MB");
        });

        it("should have planningTimeMicros with plan cache", function () {
            // Using the plan cache requires 3 runs:
            //   1st run: creates an inactive cache entry
            //   2nd run: activates the cache entry
            //   3rd run: uses the plan cache
            coll.find({a: {$gt: 50}, b: {$lt: 5}}).toArray();
            coll.find({a: {$gt: 50}, b: {$lt: 5}}).toArray();
            coll.find({a: {$gt: 50}, b: {$lt: 5}}).toArray();

            const stats = getQueryStats(conn, {collName: collName});
            assert.eq(1, stats.length, `Expected 1 query stats entry: ${tojson(stats)}`);

            const queryPlannerSection = getQueryPlannerMetrics(stats[0].metrics);

            // Verify plan cache was used on the third execution.
            assert.gt(
                Number(queryPlannerSection.fromPlanCache?.["true"] || 0),
                0,
                `Expected fromPlanCache.true > 0: ${tojson(queryPlannerSection)}`,
            );

            validatePlanningTimeMicros(stats[0].metrics);

            // The plan cache is only consulted after the shape has been planned twice: the first
            // run creates an inactive cache entry, the second activates it, the third uses it.
            validatePlanSelectionStrategy(stats[0].metrics, {multiPlanning: 2, cachedPlan: 1});

            // The costBasedRanker section should be present with 0 nDocsSampled and all-zero
            // cardinalityEstimationMethods.
            assert(
                queryPlannerSection.hasOwnProperty("costBasedRanker"),
                `costBasedRanker section should be present: ${tojson(queryPlannerSection)}`,
            );
            const cbrSection = queryPlannerSection.costBasedRanker;
            assert(
                cbrSection.hasOwnProperty("cardinalityEstimationMethods"),
                `cardinalityEstimationMethods should be present: ${tojson(cbrSection)}`,
            );
            assert.eq(
                cbrSection.cardinalityEstimationMethods,
                {
                    Histogram: NumberLong(0),
                    Sampling: NumberLong(0),
                    Heuristics: NumberLong(0),
                    Mixed: NumberLong(0),
                    Metadata: NumberLong(0),
                    Code: NumberLong(0),
                    HyperLogLog: NumberLong(0),
                    McvNdv: NumberLong(0),
                },
                `cardinalityEstimationMethods should be all zeros when CBR not used: ${tojson(cbrSection)}`,
            );
            assert.eq(
                0,
                cbrSection.nDocsSampled.sum,
                `nDocsSampled should be empty when CBR not used: ${tojson(cbrSection)}`,
            );
        });

        it("should capture planningTimeMicros and no CBR metrics when only multiplanning is used", function () {
            // Use a failpoint to inject a delay during multiplanning, guaranteeing a floor time
            // for planningTimeMicros. The 100ms value ensures that planningTime dominates total
            // query execution time.
            const waitTimeMillis = 100;

            let prevPlanRankerConfig;

            // Configure failpoint on all nodes, save the previous CBR config & disable CBR.
            const failPoints = FixtureHelpers.mapOnEachShardNode({
                db: testDB.getSiblingDB("admin"),
                func: (db) => {
                    prevPlanRankerConfig = getPlanRankerConfig(db);
                    assert.commandWorked(
                        db.adminCommand({setParameter: 1, featureFlagCostBasedRanker: false}),
                    );
                    return configureFailPoint(db, "sleepWhileMultiplanning", {ms: waitTimeMillis});
                },
                primaryNodeOnly: true,
            });

            try {
                // Use a different filter shape than the previous test to ensure multiplanning.
                coll.find({b: {$gt: 2}, c: {$lt: 3}}).toArray();

                const stats = getQueryStats(conn, {collName: collName});
                assert.eq(1, stats.length, `Expected 1 query stats entry: ${tojson(stats)}`);

                const queryPlannerSection = getQueryPlannerMetrics(stats[0].metrics);

                // Verify multiplanning was used.
                assert.gt(
                    Number(queryPlannerSection.fromMultiPlanner?.["true"] || 0),
                    0,
                    `Expected fromMultiPlanner.true > 0: ${tojson(queryPlannerSection)}`,
                );

                // Validate planningTimeMicros is within bounds:
                // waitTime < planningTime < totalExecutionTime
                validatePlanningTimeMicros(stats[0].metrics);

                // Convert planningTimeMicros to milliseconds for comparison with failpoint delay.
                const planningTimeMillis =
                    Number(queryPlannerSection.planningTimeMicros.sum) / 1000;
                assert.gt(
                    planningTimeMillis,
                    waitTimeMillis,
                    `planningTime (${planningTimeMillis}ms) should be >= failpoint delay (${waitTimeMillis}ms)`,
                );

                // The winning plan was selected by the multi-planner, so the query's planning and
                // execution time are attributed to that strategy.
                validatePlanSelectionStrategy(stats[0].metrics, {multiPlanning: 1});

                // The costBasedRanker section should be present with 0 nDocsSampled and all-zero
                // cardinalityEstimationMethods when only multiplanning was used.
                assert(
                    queryPlannerSection.hasOwnProperty("costBasedRanker"),
                    `costBasedRanker section should be present: ${tojson(queryPlannerSection)}`,
                );
                const cbrSection = queryPlannerSection.costBasedRanker;
                assert(
                    cbrSection.hasOwnProperty("cardinalityEstimationMethods"),
                    `cardinalityEstimationMethods should be present: ${tojson(cbrSection)}`,
                );
                assert.eq(
                    cbrSection.cardinalityEstimationMethods,
                    {
                        Histogram: NumberLong(0),
                        Sampling: NumberLong(0),
                        Heuristics: NumberLong(0),
                        Mixed: NumberLong(0),
                        Metadata: NumberLong(0),
                        Code: NumberLong(0),
                        HyperLogLog: NumberLong(0),
                        McvNdv: NumberLong(0),
                    },
                    `cardinalityEstimationMethods should be all zeros when CBR not used: ${tojson(cbrSection)}`,
                );
                assert.eq(
                    0,
                    cbrSection.nDocsSampled.sum,
                    `nDocsSampled should be empty when CBR not used: ${tojson(cbrSection)}`,
                );
            } finally {
                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        setPlanRankerConfig(db, prevPlanRankerConfig);
                    },
                    primaryNodeOnly: true,
                });
                failPoints.forEach((failPoint) => failPoint.off());
            }
        });

        it("should have costBasedRanker section with nDocsSampled when CBR uses sampling to pick the best plan", function () {
            // Choose maximum allowed margin of error (10%) and 95% CI for predictability.
            // This should result in a sample size of 96 documents.
            const samplingMarginOfError = 10.0;
            const confidenceInterval = "95";
            const zScore = 1.96; // Z-score for 95% confidence interval.

            let previousPlanRankerConfig;
            let previousSequentialScanFlag;
            let previousMarginOfError;
            let previousConfidenceInterval;
            try {
                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        previousPlanRankerConfig = getPlanRankerConfig(db);
                        assert.commandWorked(
                            db.adminCommand({
                                setParameter: 1,
                                featureFlagCostBasedRanker: true,
                                internalQueryPlanRanker: "costBased",
                                internalQueryCBRCEMode: "samplingCE",
                            }),
                        );
                        // Use sequential scan to make sampled documents deterministic for the assertion.
                        previousSequentialScanFlag = assert.commandWorked(
                            db.adminCommand({
                                setParameter: 1,
                                internalQuerySamplingBySequentialScan: true,
                            }),
                        ).was;
                        previousMarginOfError = assert.commandWorked(
                            db.adminCommand({
                                setParameter: 1,
                                samplingMarginOfError: samplingMarginOfError,
                            }),
                        ).was;
                        previousConfidenceInterval = assert.commandWorked(
                            db.adminCommand({
                                setParameter: 1,
                                samplingConfidenceInterval: confidenceInterval,
                            }),
                        ).was;
                    },
                    primaryNodeOnly: true,
                });

                // Execute a query that will trigger the cost-based ranker sampling CE path.
                coll.find({a: 0, b: 0}).toArray();

                // Verify that the nDocsSampled metric matches the expected sample size for the given margin of error and confidence interval.
                const stats = getQueryStats(conn, {collName: collName});
                assert.eq(1, stats.length, `Expected 1 query stats entry: ${tojson(stats)}`);
                const queryPlannerSection = getQueryPlannerMetrics(stats[0].metrics);
                assert(
                    queryPlannerSection.hasOwnProperty("costBasedRanker"),
                    `costBasedRanker section should be present when CBR is used: ${tojson(queryPlannerSection)}`,
                );
                const cbrSection = queryPlannerSection.costBasedRanker;

                // TODO SERVER-117707 Remove branch.
                if (isSbeEnabled) {
                    assert.eq(cbrSection.nDocsSampled.sum, 0);
                } else {
                    const expectedSampleSize = Math.round(
                        zScore ** 2 / ((2 * samplingMarginOfError) / 100.0) ** 2,
                    );
                    const nDocsSampled = Number(cbrSection.nDocsSampled.sum);
                    assert.eq(
                        nDocsSampled,
                        expectedSampleSize,
                        `Expected nDocsSampled == ${expectedSampleSize} (CI=${
                            confidenceInterval
                        }%, MoE=${samplingMarginOfError}%) but got ${tojson(cbrSection)}`,
                    );
                }
            } finally {
                // Reset knobs to defaults on all nodes.
                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        setPlanRankerConfig(db, previousPlanRankerConfig);
                        assert.commandWorked(
                            db.adminCommand({
                                setParameter: 1,
                                internalQuerySamplingBySequentialScan: previousSequentialScanFlag,
                            }),
                        );
                        assert.commandWorked(
                            db.adminCommand({
                                setParameter: 1,
                                samplingMarginOfError: previousMarginOfError,
                            }),
                        );
                        assert.commandWorked(
                            db.adminCommand({
                                setParameter: 1,
                                samplingConfidenceInterval: previousConfidenceInterval,
                            }),
                        );
                    },
                    primaryNodeOnly: true,
                });
            }
        });

        it("should have populated CBR metrics with samplingCE", function () {
            let prevPlanRankerConfig;
            try {
                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        prevPlanRankerConfig = getPlanRankerConfig(db);
                        assert.commandWorked(
                            db.adminCommand({
                                setParameter: 1,
                                featureFlagCostBasedRanker: true,
                                internalQueryPlanRanker: "costBased",
                                internalQueryCBRCEMode: "samplingCE",
                            }),
                        );
                    },
                    primaryNodeOnly: true,
                });

                coll.find({a: {$lt: 50}, b: 0}).toArray();

                const stats = getQueryStats(conn, {collName: collName});
                assert.eq(1, stats.length, `Expected 1 query stats entry: ${tojson(stats)}`);
                const queryPlannerSection = getQueryPlannerMetrics(stats[0].metrics);
                assert(
                    queryPlannerSection.hasOwnProperty("costBasedRanker"),
                    `costBasedRanker section should be present when CBR is used: ${tojson(queryPlannerSection)}`,
                );
                const cbrSection = queryPlannerSection.costBasedRanker;

                // TODO SERVER-117707 Remove branch.
                if (isSbeEnabled) {
                    assert.eq(cbrSection.cardinalityEstimationMethods, {
                        Histogram: NumberLong(0),
                        Sampling: NumberLong(0),
                        Heuristics: NumberLong(0),
                        Mixed: NumberLong(0),
                        Metadata: NumberLong(0),
                        Code: NumberLong(0),
                        HyperLogLog: NumberLong(0),
                        McvNdv: NumberLong(0),
                    });
                } else {
                    // 'coll' has 100 documents, which is smaller than the default sample size
                    // (384 at 5% margin, 95% CI). The sampler therefore observes every document
                    // and SamplingEstimatorImpl::makeScaledEstimate tags the CE as 'Code' - an
                    // authoritative estimate that CardinalityEstimator::clampZeroEstimates
                    // leaves alone.
                    assert.eq(cbrSection.cardinalityEstimationMethods, {
                        Histogram: NumberLong(0),
                        Sampling: NumberLong(0),
                        Heuristics: NumberLong(0),
                        Mixed: NumberLong(0),
                        Metadata: NumberLong(0),
                        Code: NumberLong(1),
                        HyperLogLog: NumberLong(0),
                        McvNdv: NumberLong(0),
                    });

                    // CBR, not the multi-planner, chose between the candidates for this shape.
                    validatePlanSelectionStrategy(stats[0].metrics, {costBased: 1});
                }
            } finally {
                // Reset knobs to defaults on all nodes.
                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        setPlanRankerConfig(db, prevPlanRankerConfig);
                    },
                    primaryNodeOnly: true,
                });
            }
        });

        it("should have CBR metrics when we return multiple solutions", function () {
            // When we return multiple accepted solutions (e.g. when CBR encounters a plan it cannot cost, like one using a sparse index),
            // verify that the CE method used is still captured.
            let prevPlanRankerConfig;
            try {
                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        prevPlanRankerConfig = getPlanRankerConfig(db);
                        assert.commandWorked(
                            db.adminCommand({
                                setParameter: 1,
                                featureFlagCostBasedRanker: true,
                                internalQueryPlanRanker: "costBased",
                                internalQueryCBRCEMode: "samplingCE",
                            }),
                        );
                    },
                    primaryNodeOnly: true,
                });

                // This query matches both indexes: the regular {d: 1} (estimable by CBR)
                // and the sparse {e: 1} (unsupported by CBR). CBR will return >1 solutions.
                multiSolnColl.find({d: {$gt: 5}, e: 3}).toArray();

                const stats = getQueryStats(conn, {collName: multiSolnCollName});
                assert.eq(1, stats.length, `Expected 1 query stats entry: ${tojson(stats)}`);

                const queryPlannerSection = getQueryPlannerMetrics(stats[0].metrics);
                assert(
                    queryPlannerSection.hasOwnProperty("costBasedRanker"),
                    `costBasedRanker section should be present when CBR is used: ${tojson(queryPlannerSection)}`,
                );
                const cbrSection = queryPlannerSection.costBasedRanker;

                // TODO SERVER-117707 Remove branch.
                if (isSbeEnabled) {
                    assert.eq(cbrSection.cardinalityEstimationMethods, {
                        Histogram: NumberLong(0),
                        Sampling: NumberLong(0),
                        Heuristics: NumberLong(0),
                        Mixed: NumberLong(0),
                        Metadata: NumberLong(0),
                        Code: NumberLong(0),
                        HyperLogLog: NumberLong(0),
                        McvNdv: NumberLong(0),
                    });
                } else {
                    // 'multiSolnColl' has 200 documents, which is smaller than the default
                    // sample size (384). The sampler observes every document, so the best CBR
                    // plan's CE is tagged 'Code' (authoritative) rather than 'Sampling'.
                    assert.eq(cbrSection.cardinalityEstimationMethods, {
                        Histogram: NumberLong(0),
                        Sampling: NumberLong(0),
                        Heuristics: NumberLong(0),
                        Mixed: NumberLong(0),
                        Metadata: NumberLong(0),
                        Code: NumberLong(1),
                        HyperLogLog: NumberLong(0),
                        McvNdv: NumberLong(0),
                    });
                    assert.gt(
                        cbrSection.nDocsSampled.sum,
                        0,
                        `nDocsSampled should be positive when CBR is used: ${tojson(cbrSection)}`,
                    );
                }
            } finally {
                // Reset knobs to defaults on all nodes.
                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        setPlanRankerConfig(db, prevPlanRankerConfig);
                    },
                    primaryNodeOnly: true,
                });
            }
        });

        it("should have no CBR metrics with mixed plan ranker (MP + CBR fallback) when we do not hit the CBR fallback", function () {
            let prevPlanRankerConfig;
            try {
                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        prevPlanRankerConfig = getPlanRankerConfig(db);
                        assert.commandWorked(
                            db.adminCommand({
                                setParameter: 1,
                                featureFlagCostBasedRanker: true,
                                internalQueryPlanRanker: "mixed",
                                internalQueryCBRCEMode: "samplingCE",
                                internalQueryMixedPlanRankingStrategy: "NoMultiplanningResults",
                            }),
                        );
                    },
                    primaryNodeOnly: true,
                });

                // We do not expect this query to hit the CBR fallback.
                const bIndexQuery = {a: {$gte: 1}, b: {$gte: 14500}, c: 1};
                mixedColl.find(bIndexQuery).toArray();

                const stats = getQueryStats(conn, {collName: mixedCollName});
                assert.eq(1, stats.length, `Expected 1 query stats entry: ${tojson(stats)}`);

                const queryPlannerSection = getQueryPlannerMetrics(stats[0].metrics);
                assert(
                    queryPlannerSection.hasOwnProperty("costBasedRanker"),
                    `costBasedRanker section should be present: ${tojson(queryPlannerSection)}`,
                );
                const cbrSection = queryPlannerSection.costBasedRanker;
                assert.eq(
                    cbrSection.cardinalityEstimationMethods,
                    {
                        Histogram: NumberLong(0),
                        Sampling: NumberLong(0),
                        Heuristics: NumberLong(0),
                        Mixed: NumberLong(0),
                        Metadata: NumberLong(0),
                        Code: NumberLong(0),
                        HyperLogLog: NumberLong(0),
                        McvNdv: NumberLong(0),
                    },
                    `cardinalityEstimationMethods should be all zeros when CBR not used: ${tojson(cbrSection)}`,
                );
                assert.eq(
                    0,
                    cbrSection.nDocsSampled.sum,
                    `nDocsSampled should be empty when CBR not used: ${tojson(cbrSection)}`,
                );
            } finally {
                // Reset knobs to defaults on all nodes.
                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        setPlanRankerConfig(db, prevPlanRankerConfig);
                    },
                    primaryNodeOnly: true,
                });
            }
        });

        it("should have populated CBR metrics with mixed plan ranker (MP + CBR fallback) when we do hit the CBR fallback", function () {
            let prevPlanRankerConfig;
            try {
                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        prevPlanRankerConfig = getPlanRankerConfig(db);
                        assert.commandWorked(
                            db.adminCommand({
                                setParameter: 1,
                                featureFlagCostBasedRanker: true,
                                internalQueryPlanRanker: "mixed",
                                internalQueryCBRCEMode: "samplingCE",
                                internalQueryMixedPlanRankingStrategy: "NoMultiplanningResults",
                            }),
                        );
                    },
                    primaryNodeOnly: true,
                });

                // We expect this query to hit the CBR fallback.
                const aIndexQuery = {a: {$gte: 1}, b: {$gte: 2}, c: 1};
                mixedColl.find(aIndexQuery).toArray();

                const stats = getQueryStats(conn, {collName: mixedCollName});
                assert.eq(1, stats.length, `Expected 1 query stats entry: ${tojson(stats)}`);

                const queryPlannerSection = getQueryPlannerMetrics(stats[0].metrics);
                assert(
                    queryPlannerSection.hasOwnProperty("costBasedRanker"),
                    `costBasedRanker section should be present when CBR is used: ${tojson(queryPlannerSection)}`,
                );
                const cbrSection = queryPlannerSection.costBasedRanker;

                // TODO SERVER-117707 Remove branch.
                if (isSbeEnabled) {
                    assert.eq(cbrSection.cardinalityEstimationMethods, {
                        Histogram: NumberLong(0),
                        Sampling: NumberLong(0),
                        Heuristics: NumberLong(0),
                        Mixed: NumberLong(0),
                        Metadata: NumberLong(0),
                        Code: NumberLong(0),
                        HyperLogLog: NumberLong(0),
                        McvNdv: NumberLong(0),
                    });
                    assert.eq(cbrSection.nDocsSampled.sum, 0);
                } else {
                    assert.eq(cbrSection.cardinalityEstimationMethods, {
                        Histogram: NumberLong(0),
                        Sampling: NumberLong(1),
                        Heuristics: NumberLong(0),
                        Mixed: NumberLong(0),
                        Metadata: NumberLong(0),
                        Code: NumberLong(0),
                        HyperLogLog: NumberLong(0),
                        McvNdv: NumberLong(0),
                    });
                    assert.gt(
                        cbrSection.nDocsSampled.sum,
                        0,
                        `nDocsSampled should be positive when CBR is used: ${tojson(cbrSection)}`,
                    );
                }
            } finally {
                // Reset knobs to defaults on all nodes.
                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        setPlanRankerConfig(db, prevPlanRankerConfig);
                    },
                    primaryNodeOnly: true,
                });
            }
        });

        it("should have no CE methods with mixed plan ranker (MP + CBR fallback) when we hit the CBR fallback with multiple solutions", function () {
            // CBRForNoMPResultsStrategy will run the MP trial period first. There will be no results produced, so we invoke CBR.
            // CBR encounters a sparse index (unsupported) alongside regular indexes, so we return >1 accepted solutions.
            // We then resume MP which picks a winner from its own (separately enumerated)
            // plans. In this scenario, no cardinalityEstimationMethods are recorded because MP picks the best plan, but nDocsSampled is
            // positive because CBR's sampling phase will set it directly.
            let prevPlanRankerConfig;
            const sparseIdxSpec = {a: 1, b: 1};
            try {
                // We temporarily add a sparse compound index {a: 1, b: 1}. All docs have both fields so the index has 15000+ entries, which is enough that the MP trial budget is exhausted before finding the rare c:1
                // matches. CBR cannot cost the sparse index, producing multiple solutions.
                assert.commandWorked(mixedColl.createIndex(sparseIdxSpec, {sparse: true}));

                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        prevPlanRankerConfig = getPlanRankerConfig(db);
                        assert.commandWorked(
                            db.adminCommand({
                                setParameter: 1,
                                featureFlagCostBasedRanker: true,
                                internalQueryPlanRanker: "mixed",
                                internalQueryCBRCEMode: "samplingCE",
                                internalQueryMixedPlanRankingStrategy: "NoMultiplanningResults",
                            }),
                        );
                    },
                    primaryNodeOnly: true,
                });

                // c: 1 matches only 2 docs (a=7001 and a=8001) out of 15000+. All plans
                // (using {a:1}, {b:1}, or the sparse {a:1,b:1}) must scan thousands of
                // entries before finding a match, so the capped MP trial produces 0 results,
                // triggering the CBR fallback.
                mixedColl.find({a: {$gte: 3}, b: {$gte: 3}, c: 1}).toArray();

                const stats = getQueryStats(conn, {collName: mixedCollName});
                assert.eq(1, stats.length, `Expected 1 query stats entry: ${tojson(stats)}`);

                const queryPlannerSection = getQueryPlannerMetrics(stats[0].metrics);
                assert(
                    queryPlannerSection.hasOwnProperty("costBasedRanker"),
                    `costBasedRanker section should be present: ${tojson(queryPlannerSection)}`,
                );
                const cbrSection = queryPlannerSection.costBasedRanker;

                // cardinalityEstimationMethods should be all zeros: the MP winner's root
                // is not in the CBR estimates map.
                assert.eq(
                    cbrSection.cardinalityEstimationMethods,
                    {
                        Histogram: NumberLong(0),
                        Sampling: NumberLong(0),
                        Heuristics: NumberLong(0),
                        Mixed: NumberLong(0),
                        Metadata: NumberLong(0),
                        Code: NumberLong(0),
                        HyperLogLog: NumberLong(0),
                        McvNdv: NumberLong(0),
                    },
                    `cardinalityEstimationMethods should be all zeros when CBR falls back to MP: ${tojson(cbrSection)}`,
                );

                // TODO SERVER-117707 Remove branch.
                if (!isSbeEnabled) {
                    // nDocsSampled should be positive because CBR's sampling phase executed
                    // (it sets nDocsSampled directly on CurOp), even though the final winner
                    // was picked by MP.
                    assert.gt(
                        cbrSection.nDocsSampled.sum,
                        0,
                        `nDocsSampled should be positive because CBR sampled: ${tojson(cbrSection)}`,
                    );
                }
            } finally {
                // Drop the temporary sparse index so other tests are unaffected.
                mixedColl.dropIndex(sparseIdxSpec);
                // Reset knobs to defaults on all nodes.
                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        setPlanRankerConfig(db, prevPlanRankerConfig);
                    },
                    primaryNodeOnly: true,
                });
            }
        });

        it("should have populated CBR metrics with mixed plan ranker (MP + CBR fallback) when we hit the CBR fallback during replanning", function () {
            let prevPlanRankerConfig;
            try {
                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        prevPlanRankerConfig = getPlanRankerConfig(db);
                        assert.commandWorked(
                            db.adminCommand({
                                setParameter: 1,
                                featureFlagCostBasedRanker: true,
                                internalQueryPlanRanker: "mixed",
                                internalQueryCBRCEMode: "samplingCE",
                                internalQueryMixedPlanRankingStrategy: "NoMultiplanningResults",
                            }),
                        );
                    },
                    primaryNodeOnly: true,
                });

                // Put a plan into the cache, we expect this query to use multiplanning.
                const bIndexQuery = {a: {$gte: 1}, b: {$gte: 14500}, c: 1};
                mixedColl.find(bIndexQuery).toArray(); // Insert inactive plan into cache
                mixedColl.find(bIndexQuery).toArray(); // Activate plan

                // Since we used multiplanning, no CBR metrics should be populated.
                let stats = getQueryStats(conn, {collName: mixedCollName});
                assert.eq(1, stats.length, `Expected 1 query stats entry: ${tojson(stats)}`);

                let queryPlannerSection = getQueryPlannerMetrics(stats[0].metrics);
                assert(
                    queryPlannerSection.hasOwnProperty("costBasedRanker"),
                    `costBasedRanker section should be present even if multiplanning was used ${tojson(queryPlannerSection)}`,
                );
                let cbrSection = queryPlannerSection.costBasedRanker;

                assert.eq(cbrSection.cardinalityEstimationMethods, {
                    Histogram: NumberLong(0),
                    Sampling: NumberLong(0),
                    Heuristics: NumberLong(0),
                    Mixed: NumberLong(0),
                    Metadata: NumberLong(0),
                    Code: NumberLong(0),
                    HyperLogLog: NumberLong(0),
                    McvNdv: NumberLong(0),
                });
                assert.eq(cbrSection.nDocsSampled.sum, 0);

                // We expect this query (same shape, different constants) to trigger replanning, and hit the CBR fallback.
                const aIndexQuery = {a: {$gte: 1}, b: {$gte: 2}, c: 1};
                mixedColl.find(aIndexQuery).toArray();

                stats = getQueryStats(conn, {collName: mixedCollName});
                assert.eq(1, stats.length, `Expected 1 query stats entry: ${tojson(stats)}`);

                queryPlannerSection = getQueryPlannerMetrics(stats[0].metrics);
                assert(
                    queryPlannerSection.hasOwnProperty("costBasedRanker"),
                    `costBasedRanker section should be present when CBR is used: ${tojson(queryPlannerSection)}`,
                );
                cbrSection = queryPlannerSection.costBasedRanker;

                // TODO SERVER-117707 Remove branch.
                if (isSbeEnabled) {
                    assert.eq(cbrSection.cardinalityEstimationMethods, {
                        Histogram: NumberLong(0),
                        Sampling: NumberLong(0),
                        Heuristics: NumberLong(0),
                        Mixed: NumberLong(0),
                        Metadata: NumberLong(0),
                        Code: NumberLong(0),
                        HyperLogLog: NumberLong(0),
                        McvNdv: NumberLong(0),
                    });
                    assert.eq(cbrSection.nDocsSampled.sum, 0);
                } else {
                    assert.eq(cbrSection.cardinalityEstimationMethods, {
                        Histogram: NumberLong(0),
                        Sampling: NumberLong(1),
                        Heuristics: NumberLong(0),
                        Mixed: NumberLong(0),
                        Metadata: NumberLong(0),
                        Code: NumberLong(0),
                        HyperLogLog: NumberLong(0),
                        McvNdv: NumberLong(0),
                    });
                    assert.gt(
                        cbrSection.nDocsSampled.sum,
                        0,
                        `nDocsSampled should be positive when CBR is used: ${tojson(cbrSection)}`,
                    );
                }
            } finally {
                // Reset knobs to defaults on all nodes.
                FixtureHelpers.mapOnEachShardNode({
                    db: testDB.getSiblingDB("admin"),
                    func: (db) => {
                        setPlanRankerConfig(db, prevPlanRankerConfig);
                    },
                    primaryNodeOnly: true,
                });
            }
        });
    });
}

runCBRMetricsTests(
    "Standalone",
    () => {
        const conn = MongoRunner.runMongod({
            setParameter: {internalQueryStatsSampleRate: 1},
        });
        assert.neq(null, conn, "mongod was unable to start up");
        return {fixture: conn, conn: conn, testDB: conn.getDB(dbName)};
    },
    (fixture) => MongoRunner.stopMongod(fixture),
);

runCBRMetricsTests(
    "Sharded",
    () => {
        const st = new ShardingTest({
            shards: 2,
            mongosOptions: {
                setParameter: {internalQueryStatsSampleRate: 1},
            },
        });
        const testDB = st.s.getDB(dbName);
        return {fixture: st, conn: st.s, testDB: testDB};
    },
    (fixture) => fixture.stop(),
);
