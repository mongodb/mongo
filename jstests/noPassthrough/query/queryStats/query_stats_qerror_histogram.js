/**
 * Tests the q-error histograms of cost-based ranker (CBR) cardinality estimates in query stats.
 *
 * The histograms live under queryPlanner.costBasedRanker.qErrorHistograms, one per measured
 * quantity: collscanDocs, ixscanDocs, ixscanKeys, ixscanSeeks and fetchDocs.
 *
 * The invariants under test, and the bug families they close:
 *   - a scan is recorded exactly once, when that scan reaches end-of-stream, no matter how many
 *     batches, getMores or sub-pipeline runs the query spans;
 *   - a scan that did not finish is never recorded, while scans of the same query that did finish
 *     still are;
 *   - sub-pipelines contribute to the same per-query total, and survive the outer cursor being
 *     killed;
 *   - multi-planner, plan-cache, tailable and change-stream executions record nothing.
 *
 * @tags: [
 *   requires_fcv_90,
 * ]
 */
import {after, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {
    getQueryPlannerMetrics,
    getQueryStats,
    resetQueryStatsStore,
} from "jstests/libs/query/query_stats_utils.js";

const dbName = jsTestName();
const collName = "testColl";
const foreignCollName = "foreignColl";

const kMetricNames = ["collscanDocs", "ixscanDocs", "ixscanKeys", "ixscanSeeks", "fetchDocs"];

describe("q-error histograms in query stats", function () {
    let conn;
    let testDB;
    let coll;
    let foreignColl;

    before(function () {
        conn = MongoRunner.runMongod({setParameter: {internalQueryStatsSampleRate: 1}});
        assert.neq(null, conn, "mongod was unable to start up");
        testDB = conn.getDB(dbName);
        coll = testDB[collName];
        coll.drop();
        for (let i = 0; i < 1000; i++) {
            assert.commandWorked(coll.insert({a: i, b: i % 10, c: i % 5}));
        }
        for (const key of ["a", "b", "c"]) {
            assert.commandWorked(coll.createIndex({[key]: 1}));
        }

        foreignColl = testDB[foreignCollName];
        foreignColl.drop();
        for (let i = 0; i < 1000; i++) {
            assert.commandWorked(foreignColl.insert({x: i, y: i % 10, z: i % 5}));
        }
        for (const key of ["x", "y"]) {
            assert.commandWorked(foreignColl.createIndex({[key]: 1}));
        }

        const cappedColl = testDB.cappedColl;
        cappedColl.drop();
        assert.commandWorked(
            testDB.createCollection("cappedColl", {capped: true, size: 1024 * 1024}),
        );
        for (let i = 0; i < 100; i++) {
            assert.commandWorked(cappedColl.insert({a: i, b: i % 10}));
        }
        assert.commandWorked(cappedColl.createIndex({a: 1}));
    });

    after(function () {
        if (conn) {
            MongoRunner.stopMongod(conn);
        }
    });

    beforeEach(function () {
        resetQueryStatsStore(conn, "1MB");
        coll.getPlanCache().clear();
        foreignColl.getPlanCache().clear();
    });

    function runWithQErrorParams(engine, fn, {flag = true, extraParams = {}} = {}) {
        runWithParamsAllNonConfigNodes(
            testDB.getSiblingDB("admin"),
            {
                featureFlagCostBasedRanker: true,
                internalQueryPlanRanker: "costBased",
                internalQueryCBRCEMode: "samplingCE",
                featureFlagQueryStatsQErrorHistogram: flag,
                // Disabled so that 'fromMultiPlanner' means what it says - see
                // 'usedMultiPlanner'. One case re-enables it deliberately, to cover the
                // works-measuring MultiPlanStage that wraps a CBR-chosen plan in production.
                internalQueryDisablePlanCache: true,
                internalQueryFrameworkControl:
                    engine === "sbe" ? "trySbeEngine" : "forceClassicEngine",
                ...extraParams,
            },
            fn,
        );
    }

    /** Total observations in one histogram, e.g. {"1": 2, "2": 1} -> 3. */
    function total(histogram) {
        return Object.values(histogram || {}).reduce((acc, count) => acc + Number(count), 0);
    }

    /** Total observations across all metrics. */
    function totalAll(histograms) {
        return Object.values(histograms || {}).reduce(
            (acc, histogram) => acc + total(histogram),
            0,
        );
    }

    function assertOnlyKnownMetrics(histograms) {
        for (const name of Object.keys(histograms)) {
            assert.contains(name, kMetricNames, "Unexpected q-error metric name", {histograms});
        }
    }

    /** Asserts that every metric recorded at most once: one query, one pass over each scan. */
    function assertEachMetricOnce(histograms) {
        assertOnlyKnownMetrics(histograms);
        for (const [name, histogram] of Object.entries(histograms)) {
            assert.lte(total(histogram), 1, `Expected '${name}' to record at most once`, {
                histograms,
            });
        }
        assert.gte(totalAll(histograms), 1, "Expected at least one observation", {histograms});
    }

    // Returns the whole queryPlanner section, not just costBasedRanker: when a histogram is
    // missing the reason is almost always in a sibling field - fromMultiPlanner or fromPlanCache
    // saying the cost-based ranker did not choose this plan - so a failure must report it.
    let lastPlanner = {};

    function getCbr(collNameFilter = collName) {
        const stats = getQueryStats(conn, {collName: collNameFilter});
        assert.eq(1, stats.length, "Expected 1 query stats entry", {stats});
        lastPlanner = getQueryPlannerMetrics(stats[0].metrics);
        return lastPlanner.costBasedRanker;
    }

    function hasHistograms(cbrSection) {
        assert(cbrSection.hasOwnProperty("qErrorHistograms"), "Expected qErrorHistograms", {
            queryPlanner: lastPlanner,
        });
        assertOnlyKnownMetrics(cbrSection.qErrorHistograms);
        return cbrSection.qErrorHistograms;
    }

    /**
     * Whether any plan of the query was selected by the multi-planner.
     *
     * This is only a meaningful signal with the plan cache disabled, which is why these tests
     * disable it: with the plan cache on, a plan the cost-based ranker chose is still wrapped in
     * a single-candidate MultiPlanStage to measure its works, and this reports true for that too.
     */
    function usedMultiPlanner() {
        return Number((lastPlanner.fromMultiPlanner || {})["true"] || 0) > 0;
    }

    /**
     * Returns the query's histograms, or null when there is nothing to assert about them.
     *
     * Cardinality estimation is sampling-based, so for a predicate where two candidate plans are
     * close the cost-based ranker can legitimately fail to separate them and hand the decision to
     * the multi-planner - an outcome this feature records nothing for, by design. Asserting that
     * histograms are present regardless would therefore fail a few runs in a few hundred on a
     * correctly behaving server.
     *
     * So assert it only when CBR did choose, which is the case the test is about. The
     * multi-planner outcome is not asserted to be empty here: 'fromMultiPlanner' is true if *any*
     * plan of the query used it, so a query whose outer plan went to the multi-planner may still
     * have a sub-pipeline that CBR chose and that correctly recorded. The dedicated
     * multi-planner exclusion test covers the empty case.
     */
    function histogramsIfCbrChosePlan(cbrSection) {
        if (usedMultiPlanner()) {
            jsTest.log.info("Skipping assertion: the multi-planner selected a plan for this run");
            return null;
        }
        return hasHistograms(cbrSection);
    }

    function noHistograms(cbrSection) {
        assert(!cbrSection.hasOwnProperty("qErrorHistograms"), "Expected no qErrorHistograms", {
            cbrSection,
        });
    }

    function noHistogramsOnAllEntries(collNameFilter = collName) {
        for (const stats of getQueryStats(conn, {collName: collNameFilter})) {
            const cbr = getQueryPlannerMetrics(stats.metrics).costBasedRanker;
            if (cbr) {
                noHistograms(cbr);
            }
        }
    }

    for (const engine of ["classic", "sbe"]) {
        describe(`${engine} engine`, function () {
            it("records histograms for a CBR find plan", function () {
                runWithQErrorParams(engine, () => {
                    coll.find({a: {$lt: 500}, b: 0}).toArray();
                    const histograms = histogramsIfCbrChosePlan(getCbr());
                    if (histograms) {
                        assertEachMetricOnce(histograms);
                    }
                });
            });

            it("records an index scan's documents, keys and seeks", function () {
                runWithQErrorParams(engine, () => {
                    coll.find({a: {$lt: 500}, b: 0}).toArray();
                    const histograms = histogramsIfCbrChosePlan(getCbr());
                    if (histograms) {
                        for (const name of ["ixscanDocs", "ixscanKeys", "ixscanSeeks"]) {
                            assert.eq(total(histograms[name]), 1, `Expected one '${name}'`, {
                                histograms,
                            });
                        }
                    }
                });
            });

            it("records each scan once across many getMore batches", function () {
                runWithQErrorParams(engine, () => {
                    // A blocking sort drains the scans during the first batch, so every
                    // subsequent getMore sees them already complete. Each must still be
                    // recorded exactly once.
                    coll.find({a: {$gte: 100}, b: {$gte: 0}})
                        .sort({c: -1})
                        .batchSize(50)
                        .toArray();
                    const histograms = histogramsIfCbrChosePlan(getCbr());
                    if (histograms) {
                        assertEachMetricOnce(histograms);
                    }
                });
            });

            it("records histograms for an exhausted aggregate cursor", function () {
                runWithQErrorParams(engine, () => {
                    coll.aggregate([{$match: {a: {$gte: 100}, b: {$gte: 0}}}, {$sort: {c: -1}}], {
                        cursor: {batchSize: 50},
                    }).toArray();
                    const histograms = histogramsIfCbrChosePlan(getCbr());
                    if (histograms) {
                        assertEachMetricOnce(histograms);
                    }
                });
            });

            it("records every completed $lookup execution", function () {
                runWithQErrorParams(
                    engine,
                    () => {
                        coll.aggregate([
                            {$match: {a: {$lt: 5}}},
                            {
                                $lookup: {
                                    from: foreignCollName,
                                    let: {aVal: "$a"},
                                    pipeline: [
                                        {$match: {x: {$gte: 100}, y: {$gte: 0}}},
                                        {$set: {lookupValue: "$$aVal"}},
                                    ],
                                    as: "matches",
                                },
                            },
                        ]).toArray();
                        const histograms = histogramsIfCbrChosePlan(getCbr());
                        if (histograms) {
                            // Five input documents, each running the sub-pipeline once.
                            assert.gte(
                                totalAll(histograms),
                                5,
                                "Expected one observation per $lookup execution",
                                {histograms},
                            );
                        }
                    },
                    // Disable the $lookup cache too, so the correlated sub-pipeline runs once
                    // per input document.
                    {extraParams: {internalDocumentSourceLookupCacheSizeBytes: 0}},
                );
            });
        });
    }

    it("records a CBR plan whose works were measured for the plan cache", function () {
        // With the plan cache on, a plan the cost-based ranker chose is still wrapped in a
        // single-candidate MultiPlanStage so its works can be cached. That is the ordinary shape
        // in production, and the recorder has to accept it while still refusing a plan the
        // multi-planner actually ranked; excluding MultiPlanStage outright would leave the
        // feature with almost no coverage, so this asserts the distinction directly.
        //
        // The assertion runs the other way round from the rest of the file: it is conditioned on
        // histograms being present, and then checks that a MultiPlanStage was in the tree. That
        // is what makes it deterministic - with the plan cache on there is no way to tell from
        // query stats whether CBR or the multi-planner chose, and CBR occasionally hands off. It
        // does mean this case asserts nothing if the feature records nothing at all, which is
        // what every other "records" case above is for.
        runWithQErrorParams(
            "classic",
            () => {
                coll.find({a: {$lt: 500}, b: 0}).toArray();
                const cbr = getCbr();
                if (!cbr.hasOwnProperty("qErrorHistograms")) {
                    jsTest.log.info("Skipping: the multi-planner chose the plan for this run");
                    return;
                }
                assert(
                    usedMultiPlanner(),
                    "Expected the recorded plan to have been wrapped in a MultiPlanStage",
                    {queryPlanner: lastPlanner},
                );
                assertEachMetricOnce(cbr.qErrorHistograms);
            },
            {extraParams: {internalQueryDisablePlanCache: false}},
        );
    });

    it("does not record a scan that never reached the end of its data", function () {
        runWithQErrorParams("classic", () => {
            // A streaming plan with no blocking stage: after one small batch the scans are still
            // mid-stream, so killing the cursor leaves them with no final cardinality.
            const cursor = coll.find({a: {$gte: 100}, b: {$gte: 0}}).batchSize(2);
            cursor.next();
            cursor.close();
            noHistograms(getCbr());
        });
    });

    it("does not record a scan truncated by an outer $limit", function () {
        runWithQErrorParams("classic", () => {
            coll.aggregate([{$match: {a: {$gte: 0}, b: {$gte: 0}}}, {$limit: 2}]).toArray();
            noHistograms(getCbr());
        });
    });

    it("records a $lookup sub-pipeline when the outer pipeline has no plan of its own", function () {
        runWithQErrorParams("classic", () => {
            testDB
                .aggregate([
                    {$documents: [{a: 1}, {a: 2}, {a: 3}]},
                    {
                        $lookup: {
                            from: foreignCollName,
                            pipeline: [{$match: {x: {$gte: 100}, y: {$gte: 0}}}],
                            as: "matches",
                        },
                    },
                ])
                .toArray();
            const stats = getQueryStats(conn, {});
            assert.eq(1, stats.length, "Expected 1 query stats entry", {stats});
            lastPlanner = getQueryPlannerMetrics(stats[0].metrics);
            const histograms = histogramsIfCbrChosePlan(lastPlanner.costBasedRanker);
            if (histograms) {
                assert.gte(totalAll(histograms), 1, "Expected an inner observation", {histograms});
            }
        });
    });

    it("records outer and $unionWith observations in one entry", function () {
        runWithQErrorParams("classic", () => {
            coll.aggregate([
                {$match: {a: {$gte: 100, $lt: 200}, b: {$gte: 0}}},
                {
                    $unionWith: {
                        coll: foreignCollName,
                        pipeline: [{$match: {x: {$gte: 100}, y: {$gte: 0}}}],
                    },
                },
            ]).toArray();
            const histograms = histogramsIfCbrChosePlan(getCbr());
            if (histograms) {
                assert.gte(totalAll(histograms), 2, "Expected outer and $unionWith observations", {
                    histograms,
                });
            }
        });
    });

    it("records completed $facet sub-pipelines", function () {
        runWithQErrorParams("classic", () => {
            coll.aggregate([
                {$match: {a: {$gte: 100, $lt: 400}, b: {$gte: 0}}},
                {
                    $facet: {
                        first: [{$match: {a: {$lt: 200}, b: {$gte: 0}}}],
                        second: [{$match: {a: {$gte: 200}, b: {$gte: 0}}}],
                    },
                },
            ]).toArray();
            const histograms = histogramsIfCbrChosePlan(getCbr());
            if (histograms) {
                assert.gte(totalAll(histograms), 1, "Expected $facet observations", {
                    histograms,
                });
            }
        });
    });

    it("records a $graphLookup sub-pipeline", function () {
        runWithQErrorParams("classic", () => {
            coll.aggregate([
                {$match: {a: {$gte: 100, $lt: 400}, b: {$gte: 0}}},
                {
                    $graphLookup: {
                        from: collName,
                        startWith: "$a",
                        connectFromField: "a",
                        connectToField: "b",
                        as: "chain",
                        maxDepth: 1,
                    },
                },
            ]).toArray();
            const histograms = histogramsIfCbrChosePlan(getCbr());
            if (histograms) {
                assert.gte(totalAll(histograms), 1, "Expected $graphLookup observations", {
                    histograms,
                });
            }
        });
    });

    it("keeps completed sub-pipeline observations when the outer cursor is killed", function () {
        runWithQErrorParams("classic", () => {
            const cursor = coll.aggregate(
                [
                    {$match: {a: {$gte: 100}, b: {$gte: 0}}},
                    {
                        $lookup: {
                            from: foreignCollName,
                            pipeline: [{$match: {x: {$gte: 100}, y: {$gte: 0}}}],
                            as: "matches",
                        },
                    },
                ],
                {cursor: {batchSize: 1}},
            );
            cursor.next();
            // The $lookup sub-pipeline ran to completion for the first input document. Killing
            // the outer cursor must not discard what it contributed.
            cursor.close();
            const histograms = histogramsIfCbrChosePlan(getCbr());
            if (histograms) {
                assert.gt(totalAll(histograms), 0, "Expected inner observations");
            }
        });
    });

    it("does not record when the feature flag is off", function () {
        runWithQErrorParams(
            "classic",
            () => {
                coll.find({a: {$lt: 600}, b: 1}).toArray();
                noHistograms(getCbr());
            },
            {flag: false},
        );
    });

    it("does not record when only multiplanning is used", function () {
        runWithParamsAllNonConfigNodes(
            testDB.getSiblingDB("admin"),
            {
                featureFlagCostBasedRanker: false,
                featureFlagQueryStatsQErrorHistogram: true,
            },
            () => {
                coll.find({b: {$gt: 2}, c: {$lt: 3}}).toArray();
                const queryPlanner = getQueryPlannerMetrics(
                    getQueryStats(conn, {collName: collName})[0].metrics,
                );
                assert.gt(
                    Number(queryPlanner.fromMultiPlanner?.["true"] || 0),
                    0,
                    "Expected multiplanning to be used",
                    {queryPlanner},
                );
                noHistograms(queryPlanner.costBasedRanker);
            },
        );
    });

    it("does not record for batched writes", function () {
        // A batched update or delete runs several statements on one OperationContext, each with
        // its own query-stats key but all sharing the per-query sink. Write plans are excluded
        // outright so no statement can publish another statement's observations.
        runWithQErrorParams(
            "classic",
            () => {
                const writeColl = testDB.writeColl;
                writeColl.drop();
                const docs = [];
                for (let i = 0; i < 500; i++) {
                    docs.push({a: i, b: i % 10});
                }
                assert.commandWorked(writeColl.insertMany(docs));
                assert.commandWorked(writeColl.createIndex({a: 1}));
                resetQueryStatsStore(conn, "1MB");

                assert.commandWorked(
                    testDB.runCommand({
                        delete: writeColl.getName(),
                        deletes: [
                            {q: {a: {$lt: 100}, b: {$gte: 0}}, limit: 0},
                            {q: {a: {$gte: 400}, b: {$gte: 0}}, limit: 0},
                        ],
                    }),
                );
                // The assertion below is only meaningful if the deletes were recorded at all.
                assert.gte(
                    getQueryStats(conn, {collName: writeColl.getName()}).length,
                    1,
                    "Expected query stats entries for the deletes",
                );
                noHistogramsOnAllEntries(writeColl.getName());
            },
            // Write commands have their own sampling knob, separate from the read one.
            {extraParams: {internalQueryStatsWriteCmdSampleRate: 1}},
        );
    });

    it("does not record for a tailable find", function () {
        runWithQErrorParams("classic", () => {
            const cursor = testDB.cappedColl
                .find({a: {$gte: 0}})
                .addOption(DBQuery.Option.tailable)
                .batchSize(2);
            assert(cursor.hasNext(), "Expected a tailable result");
            cursor.next();
            cursor.close();
            noHistogramsOnAllEntries("cappedColl");
        });
    });

    it("does not record more observations than sampled executions", function () {
        runWithQErrorParams(
            "classic",
            () => {
                // With sampling below 1 the number of sampled executions is implementation-
                // defined, but no metric may exceed one observation per sampled execution.
                for (let i = 0; i < 100; i++) {
                    coll.find({a: {$gte: i, $lt: 1000}, b: {$gte: 0}}).toArray();
                }
                const stats = getQueryStats(conn, {collName: collName});
                assert.eq(1, stats.length, "Expected 1 query stats entry", {stats});
                const cbr = getQueryPlannerMetrics(stats[0].metrics).costBasedRanker;
                if (!cbr || !cbr.hasOwnProperty("qErrorHistograms")) {
                    // Sampling no execution at all in 100 attempts is valid.
                    return;
                }
                const execCount = Number(stats[0].metrics.execCount || 0);
                assert.gt(execCount, 0, "Entry must have at least one execution", {stats});
                for (const [name, histogram] of Object.entries(cbr.qErrorHistograms)) {
                    assert.lte(
                        total(histogram),
                        execCount,
                        `'${name}' recorded more observations than sampled executions`,
                        {histogram, execCount},
                    );
                }
            },
            {extraParams: {internalQueryStatsSampleRate: 0.5}},
        );
    });

    it("does not emit histograms when CBR metrics output is disabled", function () {
        const cbrMetricsOff = MongoRunner.runMongod({
            setParameter: {
                internalQueryStatsSampleRate: 1,
                featureFlagCostBasedRanker: true,
                internalQueryPlanRanker: "costBased",
                internalQueryCBRCEMode: "samplingCE",
                featureFlagQueryStatsQErrorHistogram: true,
                featureFlagQueryStatsCBRMetrics: false,
                internalQueryFrameworkControl: "forceClassicEngine",
            },
        });
        assert.neq(null, cbrMetricsOff, "mongod was unable to start up");
        try {
            const db = cbrMetricsOff.getDB(dbName);
            const c = db[collName];
            c.drop();
            for (let i = 0; i < 200; i++) {
                assert.commandWorked(c.insert({a: i, b: i % 10}));
            }
            assert.commandWorked(c.createIndex({a: 1}));
            resetQueryStatsStore(cbrMetricsOff, "1MB");
            c.find({a: {$lt: 100}, b: 2}).toArray();

            const stats = getQueryStats(cbrMetricsOff, {collName: collName});
            assert.eq(1, stats.length, "Expected 1 query stats entry", {stats});
            const queryPlanner = getQueryPlannerMetrics(stats[0].metrics);
            assert(
                !queryPlanner.hasOwnProperty("costBasedRanker"),
                "Expected no CBR metrics when the CBR metrics flag is off",
                {queryPlanner},
            );
        } finally {
            MongoRunner.stopMongod(cbrMetricsOff);
        }
    });

    it("does not record for change streams", function () {
        const rst = new ReplSetTest({nodes: 1});
        rst.startSet();
        rst.initiate();
        try {
            const primary = rst.getPrimary();
            const adminDB = primary.getDB("admin");
            runWithParamsAllNonConfigNodes(
                adminDB,
                {
                    internalQueryStatsSampleRate: 1,
                    featureFlagCostBasedRanker: true,
                    internalQueryPlanRanker: "costBased",
                    internalQueryCBRCEMode: "samplingCE",
                    featureFlagQueryStatsQErrorHistogram: true,
                    internalQueryFrameworkControl: "forceClassicEngine",
                },
                () => {
                    const db = primary.getDB(dbName);
                    const c = db[collName];
                    c.drop();
                    for (let i = 0; i < 200; i++) {
                        assert.commandWorked(c.insert({a: i, b: i % 10}));
                    }
                    assert.commandWorked(c.createIndex({a: 1}));

                    resetQueryStatsStore(primary, "1MB");
                    const cs = c.watch([], {maxAwaitTimeMS: 100});
                    try {
                        // Drive a batch so the change stream cursor actually executes.
                        cs.hasNext();
                    } finally {
                        cs.close();
                    }

                    const csStats = getQueryStats(primary, {
                        collName: collName,
                        commandName: "aggregate",
                    });
                    assert.gte(csStats.length, 1, "Expected a change stream query stats entry", {
                        csStats,
                    });
                    for (const st of csStats) {
                        const cbr = getQueryPlannerMetrics(st.metrics).costBasedRanker;
                        if (cbr) {
                            noHistograms(cbr);
                        }
                    }
                },
            );
        } finally {
            rst.stopSet();
        }
    });
});
