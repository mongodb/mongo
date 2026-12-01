/**
 * Verifies that join optimization retries on failure while ignoring query settings (indexHints,
 * the join hint and the join method knobs, whether set globally or per-query). The retry honors
 * 'notablescan', and a retry that fails falls back to classic planning, which also fails.
 *
 * Each case makes the first planning attempt fail and checks that:
 *  - the retry produces a join plan, is flagged with 'failedPlanningWithQuerySettings' in the
 *    profiler, and leaves no stale fallback reason behind.
 *  - the retried plan is stored in the join plan cache and rebuilt from it on the next run.
 *
 * @tags: [
 *   requires_fcv_91,
 *   requires_profiling,
 *   requires_sbe,
 * ]
 */

import {assertArrayEq} from "jstests/aggregation/extras/utils.js";
import {
    getPlanStages,
    getQueryPlanner,
    getWinningPlanFromExplain,
} from "jstests/libs/query/analyze_plan.js";
import {
    assertJoinPlanCacheStats,
    joinOptUsed,
    joinTestWrapper,
    setNonArrayValidator,
} from "jstests/libs/query/join_utils.js";
import {after, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {getLatestProfilerEntry} from "jstests/libs/profiler.js";

// The id of the debug log line that records why the first planning attempt failed.
const kRetryLogId = 13967800;

describe("join optimization retry ignoring query settings", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({
            setParameter: {
                internalEnableJoinOptimization: true,
                featureFlagQueryTypeInference: true,
                // The retry logs the failed first attempt at debug level 2.
                logComponentVerbosity: tojson({query: {join: {verbosity: 2}}}),
            },
        });
        this.db = this.conn.getDB(jsTestName());

        this.hintsFor = (coll, allowedIndexes) => ({
            ns: {db: coll.getDB().getName(), coll: coll.getName()},
            allowedIndexes,
        });
        this.settings = ({hints = [], knobs} = {}) => ({
            indexHints: hints,
            ...(knobs && {queryKnobs: knobs}),
        });
        const aggOptions = (querySettings) => (querySettings ? {querySettings} : {});
        this.explain = (coll, pipeline, querySettings) =>
            coll.explain().aggregate(pipeline, aggOptions(querySettings));
        this.results = (coll, pipeline, querySettings) =>
            coll.aggregate(pipeline, aggOptions(querySettings)).toArray();

        // Runs 'fn' with the given server parameters set, restoring them afterwards.
        this.withGlobals = (globals, fn) =>
            joinTestWrapper(this.db, () => {
                if (Object.keys(globals).length > 0) {
                    assert.commandWorked(this.db.adminCommand({setParameter: 1, ...globals}));
                }
                fn();
            });
        // Packs base collection, pipeline, and the expected result computed with the classic engine.
        const makeWorkload = (coll, pipeline) => {
            let expected;
            this.withGlobals({internalEnableJoinOptimization: false}, () => {
                expected = this.results(coll, pipeline);
            });
            return {coll, pipeline, expected};
        };
        // Unpacks the workload and adds an optional join hint to the pipeline.
        this.workloadWithHint = (workload, joinHint) => {
            const {coll, pipeline, expected} = this.workloads[workload];
            return {coll, expected, pipeline: joinHint ? [joinHint, ...pipeline] : pipeline};
        };

        // Workload 'indexed' and 'indexedForeignFilter': a filter on indexedBase.k, joined to
        // indexedForeign on k = fk. 'indexedForeignFilter' adds a filter on indexedForeign.c.
        // - INLJ can probe the foreign collection through 'fk_1'.
        // - Hinted indexes in 'unusableHints' can answer neither the filter on 'k' nor a
        //   probe on 'fk', making INLJ impossible while respecting hints.
        this.indexedBase = this.db[jsTestName() + "_indexed_base"];
        this.indexedForeign = this.db[jsTestName() + "_indexed_foreign"];
        assert.commandWorked(
            this.indexedBase.insertMany(Array.from({length: 200}, (_, i) => ({_id: i, k: i}))),
        );
        assert.commandWorked(
            this.indexedForeign.insertMany(
                Array.from({length: 200}, (_, i) => ({_id: i, fk: i, c: i})),
            ),
        );
        assert.commandWorked(this.indexedBase.createIndex({k: 1}));
        assert.commandWorked(this.indexedForeign.createIndex({fk: 1}));
        assert.commandWorked(this.indexedForeign.createIndex({c: 1}));
        const indexedJoinPipeline = [
            {$match: {k: {$lt: 5}}},
            {
                $lookup: {
                    from: this.indexedForeign.getName(),
                    localField: "k",
                    foreignField: "fk",
                    as: "f",
                },
            },
            {$unwind: "$f"},
        ];
        const indexedForeignFilterJoinPipeline = [
            {$match: {k: {$lt: 5}}},
            {
                $lookup: {
                    from: this.indexedForeign.getName(),
                    localField: "k",
                    foreignField: "fk",
                    pipeline: [{$match: {c: {$lt: 10}}}],
                    as: "f",
                },
            },
            {$unwind: "$f"},
        ];
        this.unusableHints = [
            this.hintsFor(this.indexedBase, [{_id: 1}]),
            this.hintsFor(this.indexedForeign, [{c: 1}]),
        ];

        // Workload 'unindexed': a filter on unindexedBase.k, joined to unindexedForeign on j = j.
        // - No index starts with 'j', so INLJ is always impossible.
        // - Without an index on 'j', join needs a validator to know that 'j' is never an array.
        this.unindexedBase = this.db[jsTestName() + "_unindexed_base"];
        this.unindexedForeign = this.db[jsTestName() + "_unindexed_foreign"];
        assert.commandWorked(
            this.unindexedBase.insertMany(
                Array.from({length: 200}, (_, i) => ({_id: i, k: i, j: i})),
            ),
        );
        assert.commandWorked(
            this.unindexedForeign.insertMany(Array.from({length: 200}, (_, i) => ({_id: i, j: i}))),
        );
        assert.commandWorked(this.unindexedBase.createIndex({k: 1}));
        setNonArrayValidator(this.unindexedBase, ["k", "j"]);
        setNonArrayValidator(this.unindexedForeign, ["j"]);
        const unindexedJoinPipeline = [
            {$match: {k: {$lt: 5}}},
            {
                $lookup: {
                    from: this.unindexedForeign.getName(),
                    localField: "j",
                    foreignField: "j",
                    as: "f",
                },
            },
            {$unwind: "$f"},
        ];

        this.workloads = {
            indexed: makeWorkload(this.indexedBase, indexedJoinPipeline),
            indexedForeignFilter: makeWorkload(this.indexedBase, indexedForeignFilterJoinPipeline),
            unindexed: makeWorkload(this.unindexedBase, unindexedJoinPipeline),
        };

        // Filter on the unindexed field 'j', which only a collection scan can answer.
        this.unindexedFilterPipeline = [{$match: {j: {$lt: 5}}}, ...unindexedJoinPipeline.slice(1)];

        // Flush to disk so the optimizer sees stable collection sizes and picks the same join
        // method on every run.
        assert.commandWorked(this.db.adminCommand({fsync: 1}));

        // Profile every operation, so the tests can read 'failedPlanningWithQuerySettings'.
        assert.commandWorked(this.db.setProfilingLevel(2));

        // Asserts that the retry flag is set to 'expected' in the profiler.
        this.assertRetryFlag = (coll, expected, message) => {
            const profile = getLatestProfilerEntry(this.db, {"command.aggregate": coll.getName()});
            assert.eq(!!profile.failedPlanningWithQuerySettings, expected, message, {
                expected,
                profile,
            });
        };
        // Server-wide count of retries that ignored the query settings.
        this.numRetries = () =>
            this.db.adminCommand({serverStatus: 1}).metrics.query.joinOptimization
                .numJoinOptRetries;
        this.assertRetryTriggeredByFailure = (failure) => {
            const retryLogs = checkLog.getFilteredLogMessages(
                this.conn,
                kRetryLogId,
                {},
                /*severity=*/ null,
                /*isRelaxed=*/ true,
            );
            assert.eq(retryLogs.length, 1, "expected exactly one retry", {retryLogs});
            assert.eq(retryLogs[0].attr.error.code, failure, "unexpected failure", {retryLogs});
        };
        this.assertNoCollScanInCollection = (explain, coll) => {
            const usesCollScans = getPlanStages(
                getWinningPlanFromExplain(explain),
                "COLLSCAN",
            ).some((stage) => stage.nss === coll.getFullName());
            assert(!usesCollScans, "unexpected collection scan of " + coll.getName(), {explain});
        };
    });

    beforeEach(function () {
        assert.commandWorked(this.db.getSiblingDB("admin").adminCommand({clearJoinPlanCache: 1}));
        assert.commandWorked(this.db.adminCommand({clearLog: "global"}));
    });

    after(function () {
        assert.commandWorked(this.db.setProfilingLevel(0));
        MongoRunner.stopMongod(this.conn);
    });

    const kNoTableScan = {noTableScan: true};
    const kForceInlj = {enableHashJoin: false, enableNestedLoopJoin: false};
    const kGlobalForceInlj = {internalEnableHashJoin: false, internalEnableNestedLoopJoin: false};
    const kForceInljHint = {
        $_internalJoinHint: {
            perSubsetLevelMode: [{level: NumberInt(0), mode: "CHEAPEST"}],
            joinMethods: {hashJoin: false, nestedLoopJoin: false},
        },
    };

    // Each case makes the first planning attempt fail, then checks that the retry produces a join
    // plan. 'workload' picks the collections and pipeline, 'failure' is the error the first attempt
    // fails with, 'globals' are server parameters set while the case runs, 'settings' returns the
    // per-query settings, 'joinHint' is a join hint stage added to the front of the pipeline, and
    // 'assertPlan' is an optional assertion specific to the test case.
    //
    // To make enumeration fail, the cases force INLJ (through the knobs or the join hint) where it
    // cannot probe an index. The retry ignores the index hints and the join method.
    const kRetrySucceeds = [
        // The hints exclude 'k_1' and 'notablescan' forbids collection scans, so the base filter
        // on 'k' has no access path. This fails single-table access on the base side.
        {
            name: "single-table access failure on the base collection caused by indexHints",
            workload: "indexed",
            failure: ErrorCodes.NoQueryExecutionPlans,
            settings: (t) => t.settings({hints: t.unusableHints, knobs: kNoTableScan}),
            // The retry drops the index hints but still honors 'notablescan', so the base filter
            // must use 'k_1'. The foreign collection is not checked since the filter is empty and
            // 'notablescan' does not apply.
            assertPlan: (explain, t) => t.assertNoCollScanInCollection(explain, t.indexedBase),
        },
        // The hint excludes 'c_1' and 'notablescan' forbids collection scans, so the foreign
        // filter on 'c' has no access path. This fails single-table access on the foreign side.
        {
            name: "single-table access failure on the foreign collection caused by indexHints",
            workload: "indexedForeignFilter",
            failure: ErrorCodes.NoQueryExecutionPlans,
            settings: (t) =>
                t.settings({
                    hints: [t.hintsFor(t.indexedForeign, [{_id: 1}])],
                    knobs: kNoTableScan,
                }),
            // The retry drops the index hints but still honors 'notablescan', so the foreign filter
            // must use 'c_1'. Both filters are non-empty, so both collections are checked.
            assertPlan: (explain, t) => {
                t.assertNoCollScanInCollection(explain, t.indexedBase);
                t.assertNoCollScanInCollection(explain, t.indexedForeign);
            },
        },
        {
            name: "enumeration failure caused by indexHints and the join hint",
            workload: "indexed",
            failure: ErrorCodes.QueryRejectedBySettings,
            joinHint: kForceInljHint,
            settings: (t) => t.settings({hints: t.unusableHints}),
        },
        {
            name: "enumeration failure caused by indexHints and the query settings join method",
            workload: "indexed",
            failure: ErrorCodes.QueryRejectedBySettings,
            settings: (t) => t.settings({hints: t.unusableHints, knobs: kForceInlj}),
        },
        {
            name: "enumeration failure caused by indexHints and the global join method",
            workload: "indexed",
            failure: ErrorCodes.QueryRejectedBySettings,
            globals: kGlobalForceInlj,
            settings: (t) => t.settings({hints: t.unusableHints}),
        },
        {
            name: "enumeration failure caused by the join hint",
            workload: "unindexed",
            failure: ErrorCodes.QueryRejectedBySettings,
            joinHint: kForceInljHint,
        },
        {
            name: "enumeration failure caused by the query settings join method",
            workload: "unindexed",
            failure: ErrorCodes.QueryRejectedBySettings,
            settings: (t) => t.settings({knobs: kForceInlj}),
        },
        {
            name: "enumeration failure caused by the global join method",
            workload: "unindexed",
            failure: ErrorCodes.QueryRejectedBySettings,
            globals: kGlobalForceInlj,
        },
        // Random join order builds its enumeration strategy separately from the bottom-up path, so
        // this covers the retry replacing that strategy with the default one.
        {
            name: "enumeration failure caused by the global join method, random join order",
            workload: "unindexed",
            failure: ErrorCodes.QueryRejectedBySettings,
            globals: {
                ...kGlobalForceInlj,
                internalJoinReorderMode: "random",
                internalRandomJoinOrderSeed: 42,
            },
        },
    ];

    for (const {
        name,
        workload,
        failure,
        joinHint,
        globals = {},
        settings = () => undefined,
        assertPlan = () => undefined,
    } of kRetrySucceeds) {
        describe(name, function () {
            it("plans with join optimization and flags the retry in the profiler", function () {
                this.withGlobals(globals, () => {
                    const {coll, pipeline, expected} = this.workloadWithHint(workload, joinHint);
                    const querySettings = settings(this);
                    const retriesBefore = this.numRetries();
                    const explain = this.explain(coll, pipeline, querySettings);

                    assert(joinOptUsed(explain), "expected the retry to use join optimization", {
                        explain,
                    });
                    this.assertRetryFlag(coll, true, "expected the retry to be flagged");
                    assert.eq(this.numRetries(), retriesBefore + 1, "expected one counted retry");
                    this.assertRetryTriggeredByFailure(failure);
                    assertPlan(explain, this);
                    const fallbackReason = getQueryPlanner(explain).joinOptimizer?.fallbackReason;
                    assert.eq(fallbackReason, undefined, "stale fallback reason after retry", {
                        explain,
                    });
                    assertArrayEq({
                        actual: this.results(coll, pipeline, querySettings),
                        expected,
                    });
                });
            });

            // Skip the cases whose plans are never cached.
            const cacheable = !joinHint && globals.internalJoinReorderMode !== "random";
            if (!cacheable) {
                return;
            }

            it("stores the retried plan in the join plan cache and rebuilds it", function () {
                this.withGlobals(globals, () => {
                    const {coll, pipeline, expected} = this.workloadWithHint(workload, joinHint);
                    const querySettings = settings(this);
                    const run = () =>
                        assertArrayEq({
                            actual: this.results(coll, pipeline, querySettings),
                            expected,
                        });

                    // The first run misses the cache, retries, and stores the retried plan.
                    assertJoinPlanCacheStats({
                        db: this.db,
                        fn: run,
                        expectedHits: 0,
                        expectedMisses: 1,
                    });

                    // The second run rebuilds the plan from the cache and does not retry.
                    const retriesBeforeHit = this.numRetries();
                    assertJoinPlanCacheStats({
                        db: this.db,
                        fn: run,
                        expectedHits: 1,
                        expectedMisses: 0,
                    });
                    this.assertRetryFlag(coll, false, "expected a cache hit to skip planning");
                    assert.eq(this.numRetries(), retriesBeforeHit, "a cache hit must not retry");
                });
            });
        });
    }

    it("still honors notablescan when the retry fails", function () {
        // The filter on 'j' needs a collection scan, which 'notablescan' forbids, and the hinted
        // index cannot answer it. The first attempt fails and triggers a retry. The retry drops
        // the index hints, but still honors 'notablescan', so it fails too.
        // The query falls back to classic planning, which fails for the same reason.
        const querySettings = this.settings({
            hints: [this.hintsFor(this.unindexedBase, [{k: 1}])],
            knobs: kNoTableScan,
        });

        const retriesBefore = this.numRetries();
        assert.commandFailedWithCode(
            this.db.runCommand({
                aggregate: this.unindexedBase.getName(),
                pipeline: this.unindexedFilterPipeline,
                cursor: {},
                querySettings,
            }),
            ErrorCodes.NoQueryExecutionPlans,
        );
        this.assertRetryFlag(this.unindexedBase, true, "expected the retry to be flagged");
        assert.eq(this.numRetries(), retriesBefore + 1, "a failed retry must still be counted");
        this.assertRetryTriggeredByFailure(ErrorCodes.NoQueryExecutionPlans);
    });
});
