/**
 * Tests that server status tracks aggregation pipelines that run without holding an execution
 * ticket (SERVER-127796). The metrics are recorded under
 * query.aggregation.nonTicketed.{intervals,totalMillis,queries}.
 *
 * A non-ticketed interval occurs between a $cursor stage (which holds a ticket while reading) and
 * a subsequent in-memory stage such as $sort or $group. Classic's $sort/$group DocumentSources sit
 * outside the yield-instrumented PlanStage tree, so without this deliberate release they'd hold one
 * ticket for the whole blocking operation; that's specific to the classic engine. When SBE pushes
 * $sort/$group into the query solution, they run as ordinary PlanStages and yield via the normal
 * PlanYieldPolicy, so there's no comparable gap for this metric to observe. Force the classic
 * engine here so the assertions below hold regardless of which engine a given variant defaults to;
 * a couple of tests below override this to trySbeEngine to verify the SBE-specific behavior
 * directly.
 *
 * @tags: [
 *   # Uses a $accumulator with lang: "js", which requires server-side scripting.
 *   requires_scripting,
 * ]
 */

import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

const conn = MongoRunner.runMongod({
    setParameter: {
        delinquentAcquisitionIntervalMillis: 10,
        internalQueryFrameworkControl: "forceClassicEngine",
        // We read all input in one batch so that each aggregation releases its ticket exactly
        // once. This is fine because the tiny dataset never hits the byte-based batch limit.
        internalDocumentSourceCursorInitialBatchSize: 0,
    },
});
assert.neq(null, conn, "mongod failed to start");

const db = conn.getDB("test");
const coll = db.agg_non_ticketed_metrics;

describe("query.aggregation.nonTicketed serverStatus metrics", function () {
    before(function () {
        coll.drop();
        const bulk = coll.initializeUnorderedBulkOp();
        for (let i = 0; i < 100; i++) {
            bulk.insert({x: i, y: i});
        }
        assert.commandWorked(bulk.execute());
        // Create an index on y so that $cursor uses it, but x has no index, forcing in-memory sort.
        assert.commandWorked(coll.createIndex({y: 1}));
    });

    it("counters exist in serverStatus with initial value 0", function () {
        const stats = assert.commandWorked(db.adminCommand({serverStatus: 1}));
        const nonTicketed = stats.metrics.query.aggregation.nonTicketed;
        assert(nonTicketed !== undefined, "nonTicketed metrics should exist", {stats});
        assert.eq(nonTicketed.intervals, 0, "intervals should start at 0");
        assert.eq(nonTicketed.totalMillis, 0, "totalMillis should start at 0");
        assert.eq(nonTicketed.maxMillis, 0, "maxMillis should start at 0");
        assert.eq(nonTicketed.queries, 0, "queries should start at 0");
    });

    it("running an aggregate with blocking $sort increments the queries counter", function () {
        // Use the failpoint to guarantee the non-ticketed interval exceeds the 10ms threshold
        // regardless of machine speed. Single-batch reads make it the only interval we count.
        assert.commandWorked(
            db.adminCommand({
                configureFailPoint: "sleepAfterReleasingAggTicket",
                mode: {times: 1},
                data: {waitTimeMillis: 50},
            }),
        );

        const statsBefore = assert.commandWorked(db.adminCommand({serverStatus: 1})).metrics.query
            .aggregation.nonTicketed;

        // Use a scan on y (indexed) but sort on x (no index) to force an in-memory sort.
        // The $sort runs without a ticket after all docs are read via $cursor.
        assert.commandWorked(
            db.runCommand({
                aggregate: coll.getName(),
                pipeline: [{$match: {y: {$lt: 100}}}, {$sort: {x: -1}}, {$count: "total"}],
                cursor: {},
            }),
        );

        assert.commandWorked(
            db.adminCommand({configureFailPoint: "sleepAfterReleasingAggTicket", mode: "off"}),
        );

        const statsAfter = assert.commandWorked(db.adminCommand({serverStatus: 1})).metrics.query
            .aggregation.nonTicketed;

        assert.eq(statsAfter.queries, statsBefore.queries + 1, "queries should increase by 1", {
            statsBefore,
            statsAfter,
        });
        assert.eq(
            statsAfter.intervals,
            statsBefore.intervals + 1,
            "intervals should increase by 1",
            {statsBefore, statsAfter},
        );
        assert.gt(statsAfter.totalMillis, statsBefore.totalMillis, "totalMillis should increase", {
            statsBefore,
            statsAfter,
        });
    });

    it("cpuMillis excludes the off-CPU wait and the threshold-free totals see short intervals", function () {
        // The failpoint sleeps off-CPU for 200ms inside the interval, so wall time grows by at
        // least that much while CPU time stays far below it.
        const agg = () =>
            assert.commandWorked(db.adminCommand({serverStatus: 1})).metrics.query.aggregation;
        const before = agg();
        const fp = configureFailPoint(db, "sleepAfterReleasingAggTicket", {waitTimeMillis: 200});
        try {
            assert.commandWorked(
                db.runCommand({
                    aggregate: coll.getName(),
                    pipeline: [{$match: {y: {$lt: 100}}}, {$sort: {x: -1}}, {$count: "total"}],
                    cursor: {},
                }),
            );
        } finally {
            fp.off();
        }
        const after = agg();

        const wallDelta = after.nonTicketed.totalMillis - before.nonTicketed.totalMillis;
        const cpuDelta = after.nonTicketed.cpuMillis - before.nonTicketed.cpuMillis;
        assert.gte(wallDelta, 200, "wall time includes the sleep", {before, after});
        assert.lt(cpuDelta, 100, "cpu time excludes the off-CPU sleep", {before, after});
        // The $sort and the interval bookkeeping burn real CPU, so the totals must be positive
        // wherever thread CPU timers exist.
        if (getBuildInfo().buildEnvironment.target_os === "linux") {
            assert.gt(
                after.nonTicketed.allCpuMicros,
                before.nonTicketed.allCpuMicros,
                "cpu time reaches the published counters",
                {before, after},
            );
        }

        assert.eq(after.nonTicketed.allIntervals, before.nonTicketed.allIntervals + 1, {
            before,
            after,
        });
        assert.gte(after.nonTicketed.allWallMicros - before.nonTicketed.allWallMicros, 200000, {
            before,
            after,
        });
    });

    it("a $merge insert that holds its own ticket is not counted as non-ticketed time", function () {
        // $merge inserts run on the aggregate's opCtx while its non-ticketed interval is open. The
        // insert holds its own ticket, so the 300ms the failpoint spends inside it must not reach
        // the counters.
        const target = db.agg_non_ticketed_metrics_target;
        target.drop();
        assert.commandWorked(db.createCollection(target.getName()));

        const agg = () =>
            assert.commandWorked(db.adminCommand({serverStatus: 1})).metrics.query.aggregation
                .nonTicketed;
        const before = agg();
        const fp = configureFailPoint(db, "hangWithLockDuringBatchInsert", {
            nss: target.getFullName(),
            sleepFor: 300,
        });
        try {
            assert.commandWorked(
                db.runCommand({
                    aggregate: coll.getName(),
                    pipeline: [
                        {$match: {y: {$lt: 100}}},
                        {$sort: {x: -1}},
                        {$merge: {into: target.getName()}},
                    ],
                    cursor: {},
                }),
            );
            // Fails if the write never reached the failpoint, so the checks below cannot pass
            // vacuously.
            assert(fp.wait({maxTimeMS: 5000}), "the insert should have hit the failpoint");
        } finally {
            fp.off();
        }
        const after = agg();

        assert.eq(target.countDocuments({}), 100, "the $merge should have written every document");
        assert.lt(
            after.allWallMicros - before.allWallMicros,
            150 * 1000,
            "write time under its own ticket must not count as non-ticketed wall time",
            {before, after},
        );
        assert.lt(
            after.totalMillis - before.totalMillis,
            150,
            "write time under its own ticket must not count in totalMillis",
            {before, after},
        );
        target.drop();
    });

    // These pin down current behavior: the time a $merge update spends under its own ticket is not
    // counted. performUpdates has no guard like performInserts does, so if this starts failing, the
    // update path needs the same pause around the write.
    for (const whenMatched of ["merge", "replace"]) {
        it(
            "a $merge update (whenMatched: " +
                whenMatched +
                ") is not counted as non-ticketed time",
            function () {
                const target = db.agg_non_ticketed_metrics_target;
                target.drop();
                const bulk = target.initializeUnorderedBulkOp();
                for (let i = 0; i < 100; i++) {
                    bulk.insert({_id: i, z: 1});
                }
                assert.commandWorked(bulk.execute());

                const agg = () =>
                    assert.commandWorked(db.adminCommand({serverStatus: 1})).metrics.query
                        .aggregation.nonTicketed;
                const before = agg();
                // The update callsite does not pass a namespace, so the failpoint cannot be scoped with
                // 'nss'. Fire it once so only the first update sleeps.
                const fp = configureFailPoint(
                    db,
                    "hangWithLockDuringBatchUpdate",
                    {sleepFor: 300},
                    {times: 1},
                );
                try {
                    assert.commandWorked(
                        db.runCommand({
                            aggregate: coll.getName(),
                            pipeline: [
                                {$match: {y: {$lt: 100}}},
                                // Source _ids are ObjectIds, so map them onto the target's _ids to
                                // make every document a match.
                                {$project: {_id: "$x", x: 1}},
                                {$sort: {x: -1}},
                                {
                                    $merge: {
                                        into: target.getName(),
                                        on: "_id",
                                        whenMatched: whenMatched,
                                    },
                                },
                            ],
                            cursor: {},
                        }),
                    );
                    // Fails if the update never reached the failpoint, so the check below cannot pass
                    // vacuously.
                    assert(fp.wait({maxTimeMS: 5000}), "the update should have hit the failpoint");
                } finally {
                    fp.off();
                }
                const after = agg();

                assert.eq(
                    target.countDocuments({}),
                    100,
                    "the $merge should have updated every document",
                );
                assert.lt(
                    after.allWallMicros - before.allWallMicros,
                    150 * 1000,
                    "update time under its own ticket must not count as non-ticketed wall time",
                    {before, after},
                );
                target.drop();
            },
        );
    }

    it("multiple delayed release cycles in one aggregate count multiple intervals", function () {
        // The batch size doubles each time a batch fills, so an initial size of 32 loads the 100
        // docs in three batches (32, then 64, then the remaining 4) rather than four. That gives
        // three delayed releases and three intervals over the threshold.
        runWithParamsAllNonConfigNodes(
            db,
            {internalDocumentSourceCursorInitialBatchSize: 32},
            () => {
                const fp = configureFailPoint(db, "sleepAfterReleasingAggTicket", {
                    waitTimeMillis: 50,
                });

                const statsBefore = assert.commandWorked(db.adminCommand({serverStatus: 1})).metrics
                    .query.aggregation.nonTicketed;

                assert.commandWorked(
                    db.runCommand({
                        aggregate: coll.getName(),
                        pipeline: [{$match: {y: {$lt: 100}}}, {$sort: {x: -1}}, {$count: "total"}],
                        cursor: {},
                    }),
                );

                fp.off();

                const statsAfter = assert.commandWorked(db.adminCommand({serverStatus: 1})).metrics
                    .query.aggregation.nonTicketed;

                assert.eq(
                    statsAfter.queries,
                    statsBefore.queries + 1,
                    "queries should increase by 1",
                    {statsBefore, statsAfter},
                );
                assert.eq(
                    statsAfter.intervals,
                    statsBefore.intervals + 3,
                    "intervals should increase by 3",
                    {statsBefore, statsAfter},
                );
                assert.gte(
                    statsAfter.totalMillis,
                    statsBefore.totalMillis + 150,
                    "each of the three intervals should contribute at least the 50ms delay",
                    {statsBefore, statsAfter},
                );
            },
        );
    });

    it("fully pushed-down SBE aggregation does not increment the non-ticketed counters", function () {
        // A pipeline that SBE can fully absorb (scan + sort + group) collapses into a single
        // PlanExecutor call with no boundary between a $cursor and in-memory stage. SBE's sort and
        // group are ordinary PlanStages that yield via PlanYieldPolicy, so there's no long-held gap
        // here for this metric to observe.
        const prevFramework = assert.commandWorked(
            db.adminCommand({getParameter: 1, internalQueryFrameworkControl: 1}),
        ).internalQueryFrameworkControl;
        assert.commandWorked(
            db.adminCommand({setParameter: 1, internalQueryFrameworkControl: "trySbeEngine"}),
        );
        try {
            const pipeline = [{$match: {y: {$lt: 100}}}, {$sort: {x: -1}}, {$count: "total"}];
            const explainRes = assert.commandWorked(
                db.runCommand({
                    explain: {aggregate: coll.getName(), pipeline, cursor: {}},
                    verbosity: "queryPlanner",
                }),
            );
            assert(
                explainRes.queryPlanner.optimizedPipeline,
                "expected $sort/$count to be pushed down into a single SBE plan",
                {explainRes},
            );

            assert.commandWorked(
                db.adminCommand({
                    configureFailPoint: "sleepAfterReleasingAggTicket",
                    mode: {times: 1},
                    data: {waitTimeMillis: 50},
                }),
            );
            try {
                const statsBefore = assert.commandWorked(db.adminCommand({serverStatus: 1})).metrics
                    .query.aggregation.nonTicketed;

                assert.commandWorked(
                    db.runCommand({aggregate: coll.getName(), pipeline, cursor: {}}),
                );

                const statsAfter = assert.commandWorked(db.adminCommand({serverStatus: 1})).metrics
                    .query.aggregation.nonTicketed;

                assert.eq(
                    statsAfter,
                    statsBefore,
                    "no non-ticketed interval should be recorded when the whole pipeline is " +
                        "pushed into a single SBE plan",
                    {statsBefore, statsAfter},
                );
            } finally {
                assert.commandWorked(
                    db.adminCommand({
                        configureFailPoint: "sleepAfterReleasingAggTicket",
                        mode: "off",
                    }),
                );
            }
        } finally {
            assert.commandWorked(
                db.adminCommand({setParameter: 1, internalQueryFrameworkControl: prevFramework}),
            );
        }
    });

    it("SBE-backed scan with a non-pushed-down blocking stage still increments the counters", function () {
        // $accumulator runs custom JS, which SBE cannot execute, so this $group stays a classic
        // DocumentSource stage even though the scan itself is SBE-backed. It should be tracked.
        const prevFramework = assert.commandWorked(
            db.adminCommand({getParameter: 1, internalQueryFrameworkControl: 1}),
        ).internalQueryFrameworkControl;
        assert.commandWorked(
            db.adminCommand({setParameter: 1, internalQueryFrameworkControl: "trySbeEngine"}),
        );
        try {
            const pipeline = [
                {$match: {y: {$lt: 100}}},
                {
                    $group: {
                        _id: null,
                        total: {
                            $accumulator: {
                                init: function () {
                                    return 0;
                                },
                                accumulate: function (state, x) {
                                    return state + x;
                                },
                                accumulateArgs: ["$x"],
                                merge: function (s1, s2) {
                                    return s1 + s2;
                                },
                                lang: "js",
                            },
                        },
                    },
                },
            ];

            const explainRes = assert.commandWorked(
                db.runCommand({
                    explain: {aggregate: coll.getName(), pipeline, cursor: {}},
                    verbosity: "queryPlanner",
                }),
            );
            assert(
                explainRes.stages[0].$cursor.queryPlanner.winningPlan.slotBasedPlan,
                "expected the scan to run via SBE",
                {explainRes},
            );
            assert(
                explainRes.stages[1].$group,
                "expected $group to remain a separate classic DocumentSource stage",
                {explainRes},
            );

            assert.commandWorked(
                db.adminCommand({
                    configureFailPoint: "sleepAfterReleasingAggTicket",
                    mode: {times: 1},
                    data: {waitTimeMillis: 50},
                }),
            );
            try {
                const statsBefore = assert.commandWorked(db.adminCommand({serverStatus: 1})).metrics
                    .query.aggregation.nonTicketed;

                assert.commandWorked(
                    db.runCommand({aggregate: coll.getName(), pipeline, cursor: {}}),
                );

                const statsAfter = assert.commandWorked(db.adminCommand({serverStatus: 1})).metrics
                    .query.aggregation.nonTicketed;

                assert.eq(
                    statsAfter.queries,
                    statsBefore.queries + 1,
                    "queries should increase by 1",
                    {statsBefore, statsAfter},
                );
                assert.eq(
                    statsAfter.intervals,
                    statsBefore.intervals + 1,
                    "intervals should increase by 1",
                    {statsBefore, statsAfter},
                );
            } finally {
                assert.commandWorked(
                    db.adminCommand({
                        configureFailPoint: "sleepAfterReleasingAggTicket",
                        mode: "off",
                    }),
                );
            }
        } finally {
            assert.commandWorked(
                db.adminCommand({setParameter: 1, internalQueryFrameworkControl: prevFramework}),
            );
        }
    });

    it("idle time between getMore calls is not counted as non-ticketed", function () {
        // Open a multi-batch cursor. The blocking $sort runs entirely within the aggregate
        // command, so any non-ticketed interval is already closed by the time the first batch
        // is returned.
        const aggRes = assert.commandWorked(
            db.runCommand({
                aggregate: coll.getName(),
                pipeline: [{$match: {y: {$lt: 100}}}, {$sort: {x: -1}}],
                cursor: {batchSize: 1},
            }),
        );
        const cursorId = aggRes.cursor.id;
        assert.neq(cursorId, 0, "expected an open cursor");

        // Capture metrics after the aggregate command — the sort interval is already flushed.
        const statsAfterAgg = assert.commandWorked(db.adminCommand({serverStatus: 1})).metrics.query
            .aggregation.nonTicketed;

        // Sleep much longer than the 10ms threshold to simulate client idle time between
        // getMore calls. Each getMore runs on a new opCtx, so this idle time must not be
        // attributed to any non-ticketed interval.
        sleep(500);

        // Exhaust the cursor.
        let cursor = cursorId;
        while (cursor != 0) {
            const getMoreRes = assert.commandWorked(
                db.runCommand({getMore: cursor, collection: coll.getName()}),
            );
            cursor = getMoreRes.cursor.id;
        }

        const statsAfterGetMore = assert.commandWorked(db.adminCommand({serverStatus: 1})).metrics
            .query.aggregation.nonTicketed;

        // The 500ms inter-getMore idle time must not appear in the counters.
        assert.eq(
            statsAfterGetMore.intervals,
            statsAfterAgg.intervals,
            "inter-getMore idle time must not be counted as a non-ticketed interval",
        );
        assert.eq(
            statsAfterGetMore.totalMillis,
            statsAfterAgg.totalMillis,
            "inter-getMore idle time must not be counted in totalMillis",
        );
        assert.eq(
            statsAfterGetMore.queries,
            statsAfterAgg.queries,
            "no additional queries should be recorded for getMore commands",
        );
    });
});

after(function () {
    MongoRunner.stopMongod(conn);
});
