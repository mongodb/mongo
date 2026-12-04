/**
 * Confirms that when a router (mongos) change stream's transparent end-of-transaction backfill
 * rebuild fails, the logical stream's change stream accounting is still recorded.
 *
 * A change stream opened during a multi-shard transaction's commit span raises the internal
 * 'ChangeStreamEndOfTransactionBackfillRequired' kickback and is transparently rebuilt under the
 * same cursor id. The rebuild moves the old cursor's lifetime metrics onto the replacement cursor.
 * If the rebuild fails there is no replacement, so the moved metrics must be recorded directly,
 * rather than silently dropped: the stream's lifespan sample and its unreported read counters must
 * still be counted, and the open-cursor gauge must stay balanced.
 *
 * @tags: [
 *   assumes_stable_shard_list,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   requires_fcv_90,
 *   requires_sharding,
 *   uses_change_streams,
 *   uses_multi_shard_transaction,
 *   uses_transactions,
 * ]
 */

import {configureFailPoint, withFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {ServerStatusMetrics} from "jstests/libs/query/change_stream_metrics_util.js";
import {latestCapCommitEntry} from "jstests/libs/query/change_stream_end_of_transaction_util.js";
import {
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    startCommitSpanTransaction,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

// Expected error message part of a backfill error.
const kErrorMessagePart = "During an end-of-transaction change stream backfill rebuild";

const kAssertErrorMessage = "the failed rebuild error must say it happened during a rebuild";

// Skip before starting the cluster in configurations that cannot run this test: implicit v1 change
// streams (the 'showEndOfTransaction' option needs the v2 reader) and multiversion suites (the
// option does not exist on every binary). Whether the feature flag is enabled on all nodes can
// only be checked once the cluster is up; see the 'isEndOfTransactionUsable' check below.
if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

// Reads the change stream cursor metric deltas this file asserts on out of a
// 'ServerStatusMetrics.withServerStatusMetrics' diff: the number of logical streams opened, the
// number of lifespan samples recorded for closed streams, and the open-cursor gauge (which must net
// to zero). Missing leaves are treated as 0.
function cursorMetricsDelta(delta) {
    const cursor = (delta.changeStreams && delta.changeStreams.cursor) || {};
    return {
        totalOpened: cursor.totalOpened || 0,
        lifespanCount: (cursor.lifespan || {}).totalCount || 0,
        openTotal: (cursor.open || {}).total || 0,
    };
}

describe("endOfTransaction backfill rebuild failure metrics", function () {
    const dbA = jsTestName() + "_a"; // pinned to shard0
    const dbB = jsTestName() + "_b"; // pinned to shard1
    const collName = "coll";

    let st;
    let mongos;

    before(function () {
        // Periodic noops advance each shard's high water mark, which a change stream needs before
        // it will return events.
        st = new ShardingTest({
            shards: 2,
            rs: {nodes: 1, setParameter: {periodicNoopIntervalSecs: 1, writePeriodicNoops: true}},
        });
        st.stopBalancer();
        mongos = st.s;

        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbA, primaryShard: st.shard0.shardName}),
        );
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbB, primaryShard: st.shard1.shardName}),
        );
        for (const dbName of [dbA, dbB]) {
            assert.commandWorked(mongos.getDB(dbName).getCollection(collName).insertOne({_id: 0}));
        }
    });

    after(function () {
        st.stop();
    });

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "records the stream metrics when the rebuild fails",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    let txnThread = null;
                    const metricsDb = mongos.getDB(dbA);

                    const runCase = (cst) => {
                        let cursor;
                        try {
                            // Hang the watched shard's prepared commit so the transaction's commit
                            // entry on the watched shard is written only after the stream starts.
                            withFailPoint(st.shard0, "hangBeforeCommitingTxn", (hangFp) => {
                                txnThread = startCommitSpanTransaction(
                                    mongos.host,
                                    dbA,
                                    dbB,
                                    collName,
                                    {txnId: 42},
                                );
                                hangFp.wait();

                                // The transaction's commit floor is carried by the commit entry on
                                // the other, non-hung shard, which is already written. Start the
                                // stream just above that entry so the commit floor sorts below the
                                // stream's start point, while the watched shard's commit entry
                                // (written once the hang is released) sorts above it. That is what
                                // makes the stream require a lookback.
                                const collKey = dbA + "." + collName;
                                const entry = latestCapCommitEntry(st.shard1, collKey);
                                const t0 = Timestamp(entry.ts.getTime(), entry.ts.getInc() + 1);
                                cursor = cst.startWatchingChanges({
                                    pipeline: [
                                        {
                                            $changeStream: {
                                                showEndOfTransaction: "whenAvailable",
                                                startAtOperationTime: t0,
                                            },
                                        },
                                    ],
                                    collection: collName,
                                });

                                // Let the cluster time advance so the watched shard's commit entry
                                // is unambiguously written after the stream's start point once the
                                // hang is released. The stream started just above the other shard's
                                // commit entry, so without this the released commit entry could be
                                // written at a cluster time at or below the start point, and the
                                // stream would not require a lookback. The sleep must exceed the
                                // shard's periodic-noop interval (1s) so cluster time advances.
                                sleep(1200);
                            });

                            // The commit entry is not written yet, so the aggregate cannot have
                            // rebuilt: its first batch is empty and the rebuild must happen on a
                            // later getMore.
                            assert.eq(
                                cursor.firstBatch.length,
                                0,
                                "the aggregate must not rebuild before the commit entry is written",
                                {firstBatch: cursor.firstBatch},
                            );

                            // Join the committing thread before writing the sentinel so the
                            // transaction's events are ordered before the sentinel.
                            const committingThread = txnThread;
                            txnThread = null;
                            committingThread.join();
                            assert.commandWorked(
                                metricsDb.getCollection(collName).insertOne({_id: "sentinel"}),
                            );

                            // Force the transparent rebuild that the next getMore performs to fail;
                            // the failure must surface to the client, marked as a rebuild failure.
                            withFailPoint(mongos, "failEndOfTransactionBackfillRebuild", () => {
                                const err = assert.throws(
                                    () => cst.getNextChanges(cursor, 3),
                                    [],
                                    "the getMore that triggers a failed rebuild must fail",
                                );
                                assert(
                                    err.message.includes(kErrorMessagePart),
                                    kAssertErrorMessage,
                                    {err},
                                );
                            });
                        } finally {
                            if (txnThread) {
                                txnThread.join();
                            }
                        }
                    };
                    const delta = ServerStatusMetrics.withServerStatusMetrics(metricsDb, () =>
                        withChangeStreamTest(metricsDb, runCase),
                    );

                    const cursorMetrics = cursorMetricsDelta(delta);
                    // The logical stream closed with no replacement cursor, so its lifespan must
                    // still have been recorded exactly once.
                    assert.eq(
                        cursorMetrics.lifespanCount,
                        1,
                        "a failed end-of-transaction rebuild must still record the stream's lifespan",
                        {cursorMetrics},
                    );

                    // A rebuild that fails for a reason other than the rebuild cap is not counted by
                    // the rebuild success or failure counters, but its latency is still sampled
                    // because the attempt started before it failed.
                    const eot = ServerStatusMetrics.extractEndOfTransactionDelta(delta);
                    assert.eq(eot.rebuildsSucceeded, 0, {eot});
                    assert.eq(eot.rebuildsFailed, 0, {eot});
                    assert.gte(
                        eot.rebuildTimeMicrosCount,
                        1,
                        "a failed rebuild attempt must still record its latency",
                        {eot},
                    );

                    // Exactly one logical stream was opened, and the open gauge is balanced.
                    assert.eq(
                        cursorMetrics.totalOpened,
                        1,
                        "the stream must be counted exactly once",
                        {cursorMetrics},
                    );
                    assert.eq(
                        cursorMetrics.openTotal,
                        0,
                        "the failed stream must not leave an open cursor behind",
                        {cursorMetrics},
                    );
                },
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "records the stream lifespan once when the rebuild registers a cursor but the getMore fails",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    let txnThread = null;
                    const metricsDb = mongos.getDB(dbA);

                    const runCase = (cst) => {
                        let cursor;
                        try {
                            withFailPoint(st.shard0, "hangBeforeCommitingTxn", (hangFp) => {
                                txnThread = startCommitSpanTransaction(
                                    mongos.host,
                                    dbA,
                                    dbB,
                                    collName,
                                    {txnId: 43},
                                );
                                hangFp.wait();

                                const collKey = dbA + "." + collName;
                                const entry = latestCapCommitEntry(st.shard1, collKey);
                                const t0 = Timestamp(entry.ts.getTime(), entry.ts.getInc() + 1);
                                cursor = cst.startWatchingChanges({
                                    pipeline: [
                                        {
                                            $changeStream: {
                                                showEndOfTransaction: "whenAvailable",
                                                startAtOperationTime: t0,
                                            },
                                        },
                                    ],
                                    collection: collName,
                                });

                                // Let the cluster time advance so the watched shard's commit entry
                                // is unambiguously written after the stream's start point once the
                                // hang is released (see the first test case for details).
                                sleep(1200);
                            });

                            assert.eq(
                                cursor.firstBatch.length,
                                0,
                                "the aggregate must not rebuild before the commit entry is written",
                                {firstBatch: cursor.firstBatch},
                            );

                            const committingThread = txnThread;
                            txnThread = null;
                            committingThread.join();
                            assert.commandWorked(
                                metricsDb.getCollection(collName).insertOne({_id: "sentinel2"}),
                            );

                            // Force the transparent rebuild to register its replacement cursor but
                            // fail before that cursor is pinned. The failure must surface to the
                            // client, marked as a rebuild failure.
                            withFailPoint(
                                mongos,
                                "failEndOfTransactionBackfillRebuild",
                                () => {
                                    const err = assert.throws(
                                        () => cst.getNextChanges(cursor, 3),
                                        [],
                                        "the getMore must fail after the rebuild registered a " +
                                            "replacement cursor",
                                    );
                                    assert(
                                        err.message.includes(kErrorMessagePart),
                                        kAssertErrorMessage,
                                        {err},
                                    );
                                },
                                {data: {phase: "afterRegister"}},
                            );
                        } finally {
                            if (txnThread) {
                                txnThread.join();
                            }
                        }
                    };
                    const delta = ServerStatusMetrics.withServerStatusMetrics(metricsDb, () =>
                        withChangeStreamTest(metricsDb, runCase),
                    );

                    const cursorMetrics = cursorMetricsDelta(delta);
                    // The failed getMore must clean up the replacement cursor it registered rather
                    // than leave it registered with no operation to serve or close it. It records
                    // the logical stream's lifespan exactly once: the failed getMore must not record
                    // it a second time.
                    assert.eq(
                        cursorMetrics.lifespanCount,
                        1,
                        "a failed getMore after the rebuild registered a replacement cursor must " +
                            "record the stream's lifespan exactly once",
                        {cursorMetrics},
                    );

                    assert.eq(
                        cursorMetrics.totalOpened,
                        1,
                        "the stream must be counted exactly once",
                        {cursorMetrics},
                    );

                    assert.eq(
                        cursorMetrics.openTotal,
                        0,
                        "the failed stream must not leave an open cursor behind",
                        {cursorMetrics},
                    );

                    // The rebuild registered a replacement cursor and then failed at the checkout,
                    // so the attempt is not a success, but its latency is still sampled.
                    const eot = ServerStatusMetrics.extractEndOfTransactionDelta(delta);
                    assert.eq(eot.rebuildsSucceeded, 0, {eot});
                    assert.eq(eot.rebuildsFailed, 0, {eot});
                    assert.gte(eot.rebuildTimeMicrosCount, 1, {eot});
                },
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "does not count a rebuild as successful when the replacement's re-scan fails",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    let txnThread = null;
                    const metricsDb = mongos.getDB(dbA);

                    const runCase = (cst) => {
                        let cursor;
                        try {
                            withFailPoint(st.shard0, "hangBeforeCommitingTxn", (hangFp) => {
                                txnThread = startCommitSpanTransaction(
                                    mongos.host,
                                    dbA,
                                    dbB,
                                    collName,
                                    {txnId: 48},
                                );
                                hangFp.wait();

                                const collKey = dbA + "." + collName;
                                const entry = latestCapCommitEntry(st.shard1, collKey);
                                const t0 = Timestamp(entry.ts.getTime(), entry.ts.getInc() + 1);
                                cursor = cst.startWatchingChanges({
                                    pipeline: [
                                        {
                                            $changeStream: {
                                                showEndOfTransaction: "whenAvailable",
                                                startAtOperationTime: t0,
                                            },
                                        },
                                    ],
                                    collection: collName,
                                });

                                // Let the cluster time advance so the watched shard's commit entry
                                // is unambiguously written after the stream's start point once the
                                // hang is released (see the first test case for details).
                                sleep(1200);
                            });

                            assert.eq(
                                cursor.firstBatch.length,
                                0,
                                "the aggregate must not rebuild before the commit entry is written",
                                {firstBatch: cursor.firstBatch},
                            );

                            const committingThread = txnThread;
                            txnThread = null;
                            committingThread.join();
                            assert.commandWorked(
                                metricsDb.getCollection(collName).insertOne({_id: "sentinel7"}),
                            );

                            // Force the rebuild to register its replacement cursor, then fail the
                            // oplog re-scan that the next read of the replacement performs. The
                            // rebuild's outcome is recorded only after that read, so the failed
                            // re-scan must not be counted as a success.
                            withFailPoint(
                                mongos,
                                "failEndOfTransactionBackfillRebuildResume",
                                () => {
                                    assert.throws(
                                        () => cst.getNextChanges(cursor, 3),
                                        [],
                                        "the getMore must fail when the rebuild's re-scan fails",
                                    );
                                },
                            );
                        } finally {
                            if (txnThread) {
                                txnThread.join();
                            }
                        }
                    };
                    const delta = ServerStatusMetrics.withServerStatusMetrics(metricsDb, () =>
                        withChangeStreamTest(metricsDb, runCase),
                    );

                    // The replacement was registered but its re-scan failed, so the attempt is not
                    // a success, and it is not a rebuild-cap failure either. Its latency is still
                    // sampled because the attempt started before the re-scan failed.
                    const eot = ServerStatusMetrics.extractEndOfTransactionDelta(delta);
                    assert.eq(eot.rebuildsSucceeded, 0, {eot});
                    assert.eq(eot.rebuildsFailed, 0, {eot});
                    assert.gte(
                        eot.rebuildTimeMicrosCount,
                        1,
                        "a rebuild whose re-scan failed must still record its latency",
                        {eot},
                    );
                },
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "records the stream lifespan once when the rebuilt stream closes without a cursor",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    let txnThread = null;
                    const metricsDb = mongos.getDB(dbA);

                    const runCase = (cst) => {
                        let cursor;
                        try {
                            withFailPoint(st.shard0, "hangBeforeCommitingTxn", (hangFp) => {
                                txnThread = startCommitSpanTransaction(
                                    mongos.host,
                                    dbA,
                                    dbB,
                                    collName,
                                    {txnId: 44},
                                );
                                hangFp.wait();

                                const collKey = dbA + "." + collName;
                                const entry = latestCapCommitEntry(st.shard1, collKey);
                                const t0 = Timestamp(entry.ts.getTime(), entry.ts.getInc() + 1);
                                cursor = cst.startWatchingChanges({
                                    pipeline: [
                                        {
                                            $changeStream: {
                                                showEndOfTransaction: "whenAvailable",
                                                startAtOperationTime: t0,
                                            },
                                        },
                                    ],
                                    collection: collName,
                                });

                                // Let the cluster time advance so the watched shard's commit entry
                                // is unambiguously written after the stream's start point once the
                                // hang is released (see the first test case for details).
                                sleep(1200);
                            });

                            assert.eq(
                                cursor.firstBatch.length,
                                0,
                                "the aggregate must not rebuild before the commit entry is written",
                                {firstBatch: cursor.firstBatch},
                            );

                            const committingThread = txnThread;
                            txnThread = null;
                            committingThread.join();
                            assert.commandWorked(
                                metricsDb.getCollection(collName).insertOne({_id: "sentinel3"}),
                            );

                            // Force the rebuild to build a replacement cursor but register none, so
                            // the rebuilt stream closes the logical stream. The replacement cursor it
                            // built and discarded must not record a lifespan of its own: the getMore
                            // records the logical stream's lifespan once via the orphaned path.
                            const getMoreColl = cursor.ns.substring(cursor.ns.indexOf(".") + 1);
                            withFailPoint(
                                mongos,
                                "failEndOfTransactionBackfillRebuildNoCursor",
                                () => {
                                    assert.soon(() => {
                                        const res = metricsDb.runCommand({
                                            getMore: cursor.id,
                                            collection: getMoreColl,
                                            batchSize: 100,
                                        });
                                        assert.eq(res.ok, 1, "getMore failed", {res});
                                        return res.cursor.id == 0;
                                    }, "the rebuilt stream did not close without a cursor");
                                },
                                {failPointMode: "alwaysOn"},
                            );
                        } finally {
                            if (txnThread) {
                                txnThread.join();
                            }
                        }
                    };
                    const delta = ServerStatusMetrics.withServerStatusMetrics(metricsDb, () =>
                        withChangeStreamTest(metricsDb, runCase),
                    );

                    const cursorMetrics = cursorMetricsDelta(delta);
                    // The logical stream must record exactly one lifespan sample. The replacement
                    // cursor the rebuild built and discarded recorded a second, shortened sample
                    // before the fix.
                    assert.eq(
                        cursorMetrics.lifespanCount,
                        1,
                        "a rebuilt stream that closes without a cursor must record the stream's " +
                            "lifespan exactly once",
                        {cursorMetrics},
                    );

                    assert.eq(
                        cursorMetrics.totalOpened,
                        1,
                        "the stream must be counted exactly once",
                        {cursorMetrics},
                    );

                    assert.eq(
                        cursorMetrics.openTotal,
                        0,
                        "the closed stream must not leave an open cursor behind",
                        {cursorMetrics},
                    );

                    // A rebuild that closes the logical stream cleanly still completed, so it is
                    // counted as a success and its latency is sampled.
                    const eot = ServerStatusMetrics.extractEndOfTransactionDelta(delta);
                    assert.gte(eot.rebuildsSucceeded, 1, {eot});
                    assert.gte(eot.rebuildTimeMicrosCount, 1, {eot});
                    assert.eq(eot.rebuildsFailed, 0, {eot});
                },
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "removes the replacement cursor when releaseMemory touched it and the rebuild fails",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    let txnThread = null;
                    const metricsDb = mongos.getDB(dbA);

                    withChangeStreamTest(metricsDb, (cst) => {
                        let cursor;
                        try {
                            withFailPoint(st.shard0, "hangBeforeCommitingTxn", (hangFp) => {
                                txnThread = startCommitSpanTransaction(
                                    mongos.host,
                                    dbA,
                                    dbB,
                                    collName,
                                    {txnId: 45},
                                );
                                hangFp.wait();

                                const collKey = dbA + "." + collName;
                                const entry = latestCapCommitEntry(st.shard1, collKey);
                                const t0 = Timestamp(entry.ts.getTime(), entry.ts.getInc() + 1);
                                cursor = cst.startWatchingChanges({
                                    pipeline: [
                                        {
                                            $changeStream: {
                                                showEndOfTransaction: "whenAvailable",
                                                startAtOperationTime: t0,
                                            },
                                        },
                                    ],
                                    collection: collName,
                                });

                                // Let the cluster time advance so the watched shard's commit entry
                                // is unambiguously written after the stream's start point once the
                                // hang is released (see the first test case for details).
                                sleep(1200);
                            });

                            assert.eq(
                                cursor.firstBatch.length,
                                0,
                                "the aggregate must not rebuild before the commit entry is written",
                                {firstBatch: cursor.firstBatch},
                            );

                            const committingThread = txnThread;
                            txnThread = null;
                            committingThread.join();
                            assert.commandWorked(
                                metricsDb.getCollection(collName).insertOne({_id: "sentinel4"}),
                            );

                            const getMoreColl = cursor.ns.substring(cursor.ns.indexOf(".") + 1);

                            // Pause the getMore right after its rebuild has registered the
                            // replacement cursor, then have 'releaseMemory' pin and return that
                            // replacement. When the getMore then fails at the checkout, its failure
                            // cleanup must remove the orphaned replacement 'releaseMemory' left
                            // behind rather than leaving it registered.
                            //
                            // The getMore must run in this session (the cursor belongs to it), so
                            // it stays on the main connection while 'releaseMemory' runs in a
                            // background thread.
                            const rebuildHangFp = configureFailPoint(
                                mongos,
                                "hangAfterEndOfTransactionBackfillRebuildRegister",
                            );
                            const checkoutFailFp = configureFailPoint(
                                mongos,
                                "failEndOfTransactionBackfillRebuild",
                                {phase: "afterRegister"},
                                "off",
                            );
                            const releaseThread = new Thread(
                                function (host, dbName, idStr) {
                                    const conn = new Mongo(host);
                                    const admin = conn.getDB("admin");
                                    // Wait until the getMore's rebuild has registered the replacement
                                    // cursor.
                                    assert.commandWorked(
                                        admin.runCommand({
                                            waitForFailPoint:
                                                "hangAfterEndOfTransactionBackfillRebuildRegister",
                                            timesEntered: 1,
                                            maxTimeMS: 60 * 1000,
                                        }),
                                    );
                                    // Pin and return the replacement cursor without taking it over
                                    // for serving.
                                    const releaseRes = conn
                                        .getDB(dbName)
                                        .runCommand({releaseMemory: [NumberLong(idStr)]});
                                    // Let the paused getMore fail at the checkout.
                                    assert.commandWorked(
                                        admin.runCommand({
                                            configureFailPoint:
                                                "failEndOfTransactionBackfillRebuild",
                                            mode: "alwaysOn",
                                            data: {phase: "afterRegister"},
                                        }),
                                    );
                                    assert.commandWorked(
                                        admin.runCommand({
                                            configureFailPoint:
                                                "hangAfterEndOfTransactionBackfillRebuildRegister",
                                            mode: "off",
                                        }),
                                    );
                                    return releaseRes;
                                },
                                mongos.host,
                                dbA,
                                cursor.id.toString().replace(/[^0-9]/g, ""),
                            );
                            let getMoreRes;
                            try {
                                releaseThread.start();
                                // The rebuild is only triggered once the getMore reads the
                                // transaction's commit entry, which may take a few getMores. The
                                // getMore that triggers it pauses inside the rebuild; the
                                // background thread releases it once it has touched the
                                // replacement, and it then fails at the checkout.
                                assert.soon(
                                    () => {
                                        getMoreRes = metricsDb.runCommand({
                                            getMore: cursor.id,
                                            collection: getMoreColl,
                                            batchSize: 100,
                                        });
                                        return getMoreRes.ok === 0;
                                    },
                                    "the getMore triggering the rebuild did not fail",
                                    60 * 1000,
                                );
                            } finally {
                                releaseThread.join();
                                checkoutFailFp.off();
                                rebuildHangFp.off();
                            }
                            assert.commandWorked(releaseThread.returnData());

                            // The orphaned replacement cursor must have been removed, so its id is
                            // no longer registered.
                            const killRes = metricsDb.runCommand({
                                killCursors: collName,
                                cursors: [cursor.id],
                            });
                            assert.eq(
                                killRes.cursorsNotFound.length,
                                1,
                                "the orphaned replacement cursor must have been removed",
                                {killRes},
                            );
                        } finally {
                            if (txnThread) {
                                txnThread.join();
                            }
                        }
                    });
                },
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "removes the replacement cursor when releaseMemory still holds it and the rebuild fails",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    let txnThread = null;
                    const metricsDb = mongos.getDB(dbA);

                    withChangeStreamTest(metricsDb, (cst) => {
                        let cursor;
                        try {
                            withFailPoint(st.shard0, "hangBeforeCommitingTxn", (hangFp) => {
                                txnThread = startCommitSpanTransaction(
                                    mongos.host,
                                    dbA,
                                    dbB,
                                    collName,
                                    {txnId: 47},
                                );
                                hangFp.wait();

                                const collKey = dbA + "." + collName;
                                const entry = latestCapCommitEntry(st.shard1, collKey);
                                const t0 = Timestamp(entry.ts.getTime(), entry.ts.getInc() + 1);
                                cursor = cst.startWatchingChanges({
                                    pipeline: [
                                        {
                                            $changeStream: {
                                                showEndOfTransaction: "whenAvailable",
                                                startAtOperationTime: t0,
                                            },
                                        },
                                    ],
                                    collection: collName,
                                });

                                // Let the cluster time advance so the watched shard's commit entry
                                // is unambiguously written after the stream's start point once the
                                // hang is released (see the first test case for details).
                                sleep(1200);
                            });

                            assert.eq(
                                cursor.firstBatch.length,
                                0,
                                "the aggregate must not rebuild before the commit entry is written",
                                {firstBatch: cursor.firstBatch},
                            );

                            const committingThread = txnThread;
                            txnThread = null;
                            committingThread.join();
                            assert.commandWorked(
                                metricsDb.getCollection(collName).insertOne({_id: "sentinel6"}),
                            );

                            const getMoreColl = cursor.ns.substring(cursor.ns.indexOf(".") + 1);
                            const cursorIdStr = cursor.id.toString().replace(/[^0-9]/g, "");

                            // Pause the getMore right after its rebuild has registered the
                            // replacement cursor, then have 'releaseMemory' pin that replacement and
                            // stay pinned. When the getMore then fails at the checkout, its failure
                            // cleanup runs while 'releaseMemory' still holds the replacement, so it
                            // must arrange for the replacement to be removed when 'releaseMemory'
                            // returns it rather than leave it registered.
                            const checkoutFailFp = configureFailPoint(
                                mongos,
                                "failEndOfTransactionBackfillRebuild",
                                {phase: "afterRegister"},
                            );
                            const rebuildHangFp = configureFailPoint(
                                mongos,
                                "hangAfterEndOfTransactionBackfillRebuildRegister",
                            );
                            const releaseHangFp = configureFailPoint(
                                mongos,
                                "clusterReleaseMemoryHangAfterPinCursor",
                            );
                            // 'timesEntered' is cumulative, so wait for one more entry than the
                            // count observed when the fail point was configured.
                            const registerTarget = rebuildHangFp.timesEntered + 1;
                            const releaseTarget = releaseHangFp.timesEntered + 1;
                            const releaseThread = new Thread(
                                function (host, dbName, idStr, registerTarget) {
                                    const conn = new Mongo(host);
                                    const admin = conn.getDB("admin");
                                    // Wait until the getMore's rebuild has registered the replacement
                                    // cursor.
                                    assert.commandWorked(
                                        admin.runCommand({
                                            waitForFailPoint:
                                                "hangAfterEndOfTransactionBackfillRebuildRegister",
                                            timesEntered: registerTarget,
                                            maxTimeMS: 60 * 1000,
                                        }),
                                    );
                                    // Pin the replacement cursor and stay pinned (the
                                    // 'clusterReleaseMemoryHangAfterPinCursor' fail point blocks
                                    // here until it is disabled).
                                    return conn
                                        .getDB(dbName)
                                        .runCommand({releaseMemory: [NumberLong(idStr)]});
                                },
                                mongos.host,
                                dbA,
                                cursorIdStr,
                                registerTarget,
                            );
                            const orchestrateThread = new Thread(
                                function (host, releaseTarget) {
                                    const conn = new Mongo(host);
                                    const admin = conn.getDB("admin");
                                    // Wait until 'releaseMemory' has pinned the replacement cursor.
                                    assert.commandWorked(
                                        admin.runCommand({
                                            waitForFailPoint:
                                                "clusterReleaseMemoryHangAfterPinCursor",
                                            timesEntered: releaseTarget,
                                            maxTimeMS: 60 * 1000,
                                        }),
                                    );
                                    // Release the paused getMore so it fails at the checkout and
                                    // runs its cleanup while 'releaseMemory' still holds the
                                    // replacement.
                                    assert.commandWorked(
                                        admin.runCommand({
                                            configureFailPoint:
                                                "hangAfterEndOfTransactionBackfillRebuildRegister",
                                            mode: "off",
                                        }),
                                    );
                                    return true;
                                },
                                mongos.host,
                                releaseTarget,
                            );

                            let getMoreRes;
                            try {
                                releaseThread.start();
                                orchestrateThread.start();
                                // The rebuild is only triggered once the getMore reads the
                                // transaction's commit entry, which may take a few getMores. The
                                // getMore that triggers it pauses inside the rebuild and fails at
                                // the checkout once it is released.
                                assert.soon(
                                    () => {
                                        getMoreRes = metricsDb.runCommand({
                                            getMore: cursor.id,
                                            collection: getMoreColl,
                                            batchSize: 100,
                                        });
                                        return getMoreRes.ok === 0;
                                    },
                                    "the getMore triggering the rebuild did not fail",
                                    60 * 1000,
                                );
                            } finally {
                                // Let 'releaseMemory' return the replacement it was holding.
                                releaseHangFp.off();
                                releaseThread.join();
                                orchestrateThread.join();
                                checkoutFailFp.off();
                                rebuildHangFp.off();
                            }
                            assert.commandWorked(releaseThread.returnData());

                            // The cleanup marked the still-pinned replacement for removal, so
                            // 'releaseMemory' returning it destroyed it: the id is no longer
                            // registered.
                            const killRes = metricsDb.runCommand({
                                killCursors: collName,
                                cursors: [cursor.id],
                            });
                            assert.eq(
                                killRes.cursorsNotFound.length,
                                1,
                                "the replacement cursor held by releaseMemory must have been " +
                                    "removed when it was returned",
                                {killRes},
                            );
                        } finally {
                            if (txnThread) {
                                txnThread.join();
                            }
                        }
                    });
                },
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "records the stream metrics when a killCursors arrives during the rebuild",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    let txnThread = null;
                    const metricsDb = mongos.getDB(dbA);

                    const runCase = (cst) => {
                        let cursor;
                        try {
                            withFailPoint(st.shard0, "hangBeforeCommitingTxn", (hangFp) => {
                                txnThread = startCommitSpanTransaction(
                                    mongos.host,
                                    dbA,
                                    dbB,
                                    collName,
                                    {txnId: 46},
                                );
                                hangFp.wait();

                                const collKey = dbA + "." + collName;
                                const entry = latestCapCommitEntry(st.shard1, collKey);
                                const t0 = Timestamp(entry.ts.getTime(), entry.ts.getInc() + 1);
                                cursor = cst.startWatchingChanges({
                                    pipeline: [
                                        {
                                            $changeStream: {
                                                showEndOfTransaction: "whenAvailable",
                                                startAtOperationTime: t0,
                                            },
                                        },
                                    ],
                                    collection: collName,
                                });

                                // Let the cluster time advance so the watched shard's commit entry
                                // is unambiguously written after the stream's start point once the
                                // hang is released (see the first test case for details).
                                sleep(1200);
                            });

                            assert.eq(
                                cursor.firstBatch.length,
                                0,
                                "the aggregate must not rebuild before the commit entry is written",
                                {firstBatch: cursor.firstBatch},
                            );

                            const committingThread = txnThread;
                            txnThread = null;
                            committingThread.join();
                            assert.commandWorked(
                                metricsDb.getCollection(collName).insertOne({_id: "sentinel5"}),
                            );

                            const getMoreColl = cursor.ns.substring(cursor.ns.indexOf(".") + 1);

                            // Pause the getMore right after its rebuild has registered the
                            // replacement cursor, then kill the cursor id from a background thread.
                            // When the paused getMore resumes it observes the pending kill and
                            // disposes the replacement instead of serving it.
                            const rebuildHangFp = configureFailPoint(
                                mongos,
                                "hangAfterEndOfTransactionBackfillRebuildRegister",
                            );
                            const killThread = new Thread(
                                function (host, dbName, coll, idStr) {
                                    const conn = new Mongo(host);
                                    const admin = conn.getDB("admin");
                                    // Wait until the getMore's rebuild has registered the
                                    // replacement cursor.
                                    assert.commandWorked(
                                        admin.runCommand({
                                            waitForFailPoint:
                                                "hangAfterEndOfTransactionBackfillRebuildRegister",
                                            timesEntered: 1,
                                            maxTimeMS: 60 * 1000,
                                        }),
                                    );
                                    const killRes = conn.getDB(dbName).runCommand({
                                        killCursors: coll,
                                        cursors: [NumberLong(idStr)],
                                    });
                                    // Release the paused getMore so it observes the pending kill.
                                    assert.commandWorked(
                                        admin.runCommand({
                                            configureFailPoint:
                                                "hangAfterEndOfTransactionBackfillRebuildRegister",
                                            mode: "off",
                                        }),
                                    );
                                    return killRes;
                                },
                                mongos.host,
                                dbA,
                                collName,
                                cursor.id.toString().replace(/[^0-9]/g, ""),
                            );
                            let getMoreRes;
                            try {
                                killThread.start();
                                assert.soon(
                                    () => {
                                        getMoreRes = metricsDb.runCommand({
                                            getMore: cursor.id,
                                            collection: getMoreColl,
                                            batchSize: 100,
                                        });
                                        return getMoreRes.ok === 0;
                                    },
                                    "the getMore triggering the rebuild did not fail",
                                    60 * 1000,
                                );
                            } finally {
                                killThread.join();
                                rebuildHangFp.off();
                            }
                            assert.commandWorked(killThread.returnData());

                            // The killed replacement cursor must have been removed, so its id is no
                            // longer registered.
                            const killRes = metricsDb.runCommand({
                                killCursors: collName,
                                cursors: [cursor.id],
                            });
                            assert.eq(
                                killRes.cursorsNotFound.length,
                                1,
                                "the killed replacement cursor must have been removed",
                                {killRes},
                            );
                        } finally {
                            if (txnThread) {
                                txnThread.join();
                            }
                        }
                    };
                    const delta = ServerStatusMetrics.withServerStatusMetrics(metricsDb, () =>
                        withChangeStreamTest(metricsDb, runCase),
                    );

                    const cursorMetrics = cursorMetricsDelta(delta);
                    // The logical stream must record exactly one lifespan sample and be counted
                    // once, with the open gauge balanced.
                    assert.eq(
                        cursorMetrics.lifespanCount,
                        1,
                        "a stream killed during its rebuild must record its lifespan exactly once",
                        {cursorMetrics},
                    );

                    assert.eq(
                        cursorMetrics.totalOpened,
                        1,
                        "the stream must be counted exactly once",
                        {cursorMetrics},
                    );

                    assert.eq(
                        cursorMetrics.openTotal,
                        0,
                        "the killed stream must not leave an open cursor behind",
                        {cursorMetrics},
                    );
                },
            );
        },
    );
});
