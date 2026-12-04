/**
 * Confirms that a router (mongos) change stream makes progress and delivers the correct results
 * when a transparent end-of-transaction backfill rebuild's oplog re-scan outlasts the getMore's
 * await-data timeout.
 *
 * A rebuild registers its replacement cursor with an empty first batch, so the oplog re-scan runs
 * lazily on the caller's next read. If that re-scan is slower than the getMore's await-data
 * deadline, the read returns an empty batch before the re-scan has caught up. The stream must keep
 * the cursor alive and resume the in-flight re-scan on a later getMore, rather than dropping the
 * events it was re-scanning.
 *
 * Two coordinated transactions each straddle the cluster stream's start point, so the stream is
 * rebuilt twice. Each rebuild's re-scan is delayed past a short getMore 'maxTimeMS'. The test drives
 * getMores with that short timeout and asserts that the stream returned at least one empty batch
 * (proving a re-scan outlasted the deadline) and still delivered both transactions' inserts and
 * endOfTransaction events, followed by the sentinel, in order.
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

import {withFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {withTwoStraddlingTransactions} from "jstests/libs/query/change_stream_end_of_transaction_util.js";
import {
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

// Skip before starting the cluster in configurations that cannot run this test: implicit v1 change
// streams (the 'showEndOfTransaction' option needs the v2 reader) and multiversion suites (the
// option does not exist on every binary). Whether the feature flag is enabled on all nodes can only
// be checked once the cluster is up; see the 'isEndOfTransactionUsable' check below.
if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("endOfTransaction backfill slow re-scan", function () {
    const dbA = jsTestName() + "_a"; // pinned to shard0
    const dbB = jsTestName() + "_b"; // pinned to shard1
    const collName = "coll";

    let st;
    let mongos;

    before(function () {
        // Periodic noops advance the shards' and the config server's high water marks, which a
        // whole-cluster change stream needs before it will return events. Without them the stream
        // opened by this test stalls.
        st = new ShardingTest({
            shards: 2,
            rs: {nodes: 1, setParameter: {periodicNoopIntervalSecs: 1, writePeriodicNoops: true}},
            configOptions: {
                setParameter: {periodicNoopIntervalSecs: 1, writePeriodicNoops: true},
            },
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
        if (st) {
            st.stop();
        }
    });

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "resumes the backfill and delivers all events when a rebuild's re-scan outlasts the " +
            "await-data timeout",
        function () {
            // Two straddling transactions force exactly two rebuilds. Delay each rebuild's re-scan
            // well past the short getMore await-data timeout below, so the triggering getMore
            // returns an empty batch while the re-scan is still in progress.
            withTwoStraddlingTransactions(
                2,
                collName,
                (cst, cursor, getMoreColl, release) => {
                    withFailPoint(
                        mongos,
                        "delayEndOfTransactionBackfillRescan",
                        () => {
                            release();
                            assert.commandWorked(
                                mongos
                                    .getDB(dbA)
                                    .getCollection(collName)
                                    .insertOne({_id: "sentinel"}),
                            );

                            const observed = [];
                            let emptyBatches = 0;
                            assert.soon(
                                () => {
                                    const res = mongos.getDB("admin").runCommand({
                                        getMore: cursor.id,
                                        collection: getMoreColl,
                                        batchSize: 100,
                                        maxTimeMS: 300,
                                    });
                                    assert.eq(
                                        res.ok,
                                        1,
                                        "getMore failed during a slow backfill rebuild",
                                        {res},
                                    );
                                    if (res.cursor.nextBatch.length === 0) {
                                        emptyBatches++;
                                    }
                                    observed.push(...res.cursor.nextBatch);
                                    return observed.some(
                                        (e) => e.documentKey && e.documentKey._id === "sentinel",
                                    );
                                },
                                "the stream did not make progress after a slow rebuild",
                                60 * 1000,
                            );

                            // A delayed re-scan must have outlasted the short await-data timeout, so
                            // the stream returned an empty batch before resuming on a later getMore.
                            assert.gte(
                                emptyBatches,
                                1,
                                "expected a slow rebuild's re-scan to return an empty batch",
                                {emptyBatches, observed},
                            );

                            // Both transactions' inserts and endOfTransaction events must be
                            // delivered, and the sentinel must come last.
                            for (const id of ["A", "B"]) {
                                assert(
                                    observed.some(
                                        (e) =>
                                            e.operationType === "insert" &&
                                            e.documentKey &&
                                            e.documentKey._id === id,
                                    ),
                                    "a transaction's insert was not delivered",
                                    {id, observed},
                                );
                            }
                            assert.eq(
                                observed.filter((e) => e.operationType === "endOfTransaction")
                                    .length,
                                2,
                                "expected one endOfTransaction event per transaction",
                                {observed},
                            );
                            assert.eq(
                                observed[observed.length - 1].documentKey._id,
                                "sentinel",
                                "the sentinel must be the last event",
                                {observed},
                            );
                        },
                        {data: {seconds: 2}},
                    );
                },
                {mongos, st, dbA, dbB, showEndOfTransaction: "required"},
            );
        },
    );
});
