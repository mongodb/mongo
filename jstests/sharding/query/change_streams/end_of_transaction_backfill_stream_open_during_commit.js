/**
 * Confirms how a router (mongos) change stream behaves when it opens during the commit span of a
 * multi-shard transaction and is therefore forced to transparently rebuild itself for an
 * end-of-transaction backfill.
 *
 * A stream opened during the commit span raises the internal
 * 'ChangeStreamEndOfTransactionBackfillRequired' kickback and is transparently rebuilt under the
 * same cursor id, without the consumer observing a new cursor. Two invariants are covered:
 *
 *  - Events written after the stream opened but before its rebuild are still delivered: a
 *    brand-new stream resolves its start point to "now" only in the parsed stage's local
 *    specification, and the rebuild must make that resolved start point explicit so that it does
 *    not re-resolve a later "now" and suppress the events written in between.
 *  - The rebuild counts exactly one change stream cursor in the open metrics: the consumer opened a
 *    single logical stream, so 'changeStreams.cursor.totalOpened' must increase by exactly one no
 *    matter how many internal rebuilds happen.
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
import {after, before, beforeEach, describe} from "jstests/libs/mochalite.js";
import {ServerStatusMetrics} from "jstests/libs/query/change_stream_metrics_util.js";
import {
    collectUntilSentinel,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    startCommitSpanTransaction,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

// Skip before starting the cluster in configurations that cannot run this test: implicit v1 change
// streams (the 'showEndOfTransaction' option needs the v2 reader) and multiversion suites (the
// option does not exist on every binary). Whether the feature flag is enabled on all nodes can
// only be checked once the cluster is up; see the 'isEndOfTransactionUsable' check below.
if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("endOfTransaction backfill for a stream opened during a commit span", function () {
    const dbA = jsTestName() + "_a"; // pinned to shard0
    const dbB = jsTestName() + "_b"; // pinned to shard1
    const collName = "coll";

    let st;
    let mongos;

    before(function () {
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
    });

    beforeEach(function () {
        // Reset the seed state so that each case can run independently of the others.
        for (const dbName of [dbA, dbB]) {
            const coll = mongos.getDB(dbName).getCollection(collName);
            coll.drop();
            assert.commandWorked(coll.insertOne({_id: 0}));
        }
    });

    after(function () {
        st.stop();
    });

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "delivers events written after the stream opened and before its rebuild",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    let txnThread = null;
                    withChangeStreamTest(mongos.getDB(dbA), (cst) => {
                        let cursor;
                        try {
                            withFailPoint(st.shard0, "hangBeforeCommitingTxn", (hangFp) => {
                                txnThread = startCommitSpanTransaction(
                                    mongos.host,
                                    dbA,
                                    dbB,
                                    collName,
                                );
                                hangFp.wait();

                                // Open the stream with no explicit start option: its start point
                                // resolves to "now".
                                cursor = cst.startWatchingChanges({
                                    pipeline: [
                                        {$changeStream: {showEndOfTransaction: "whenAvailable"}},
                                    ],
                                    collection: collName,
                                });

                                // A plain event written after the stream opened must still be
                                // delivered, even though the stream rebuilds for the lookback.
                                assert.commandWorked(
                                    mongos
                                        .getDB(dbA)
                                        .getCollection(collName)
                                        .insertOne({_id: "after-open"}),
                                );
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

                            const committingThread = txnThread;
                            txnThread = null;
                            committingThread.join();
                            assert.commandWorked(
                                mongos
                                    .getDB(dbA)
                                    .getCollection(collName)
                                    .insertOne({_id: "sentinel"}),
                            );

                            // Consume until the sentinel. The event written after the stream opened
                            // must appear in the delivered events.
                            let events;
                            const metricDelta = ServerStatusMetrics.withServerStatusMetrics(
                                mongos.getDB(dbA),
                                () => {
                                    events = collectUntilSentinel(
                                        cst,
                                        cursor,
                                        collName,
                                        "sentinel",
                                    );
                                },
                            );
                            const ids = events
                                .filter((e) => e.documentKey)
                                .map((e) => e.documentKey._id);
                            assert(
                                ids.some((id) => bsonWoCompare(id, "after-open") === 0),
                                "the event written after the fresh stream opened was silently dropped",
                                {events},
                            );

                            // The rebuild delivers the transaction's endOfTransaction event and
                            // bumps the client PBRT to the emitted token.
                            const eot =
                                ServerStatusMetrics.extractEndOfTransactionDelta(metricDelta);
                            assert.gte(eot.emitted, 1, {eot});
                            assert.gte(eot.pbrtBumps, 1, {eot});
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
        "counts a rebuilt stream exactly once",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    let txnThread = null;
                    let totalOpenedBefore = null;
                    withChangeStreamTest(mongos.getDB(dbA), (cst) => {
                        let cursor;
                        try {
                            // Open the stream while shard0's commit is hung, so the transaction's
                            // commit span straddles the stream's start point and the stream is
                            // forced to rebuild itself from the commit floor once the commit entry
                            // becomes visible.
                            withFailPoint(st.shard0, "hangBeforeCommitingTxn", (hangFp) => {
                                txnThread = startCommitSpanTransaction(
                                    mongos.host,
                                    dbA,
                                    dbB,
                                    collName,
                                );
                                hangFp.wait();

                                totalOpenedBefore = ServerStatusMetrics.getCsCursorTotalOpened(
                                    mongos.getDB(dbA),
                                );

                                cursor = cst.startWatchingChanges({
                                    pipeline: [
                                        {$changeStream: {showEndOfTransaction: "whenAvailable"}},
                                    ],
                                    collection: collName,
                                });

                                // Opening the stream must count exactly one cursor, even though the
                                // stream will rebuild itself on a later getMore.
                                assert.eq(
                                    totalOpenedBefore + 1,
                                    ServerStatusMetrics.getCsCursorTotalOpened(mongos.getDB(dbA)),
                                    "opening the stream must count exactly one change stream " +
                                        "cursor",
                                );
                            });

                            // Releasing the fail point above let the hung commit proceed. Join the
                            // committing thread before writing the sentinel so the transaction's
                            // events are ordered before the sentinel.
                            const committingThread = txnThread;
                            txnThread = null;
                            committingThread.join();
                            assert.commandWorked(
                                mongos
                                    .getDB(dbA)
                                    .getCollection(collName)
                                    .insertOne({_id: "sentinel"}),
                            );
                            collectUntilSentinel(cst, cursor, collName, "sentinel");

                            // The transparent rebuild must not have counted a second stream.
                            assert.eq(
                                totalOpenedBefore + 1,
                                ServerStatusMetrics.getCsCursorTotalOpened(mongos.getDB(dbA)),
                                "a transparent end-of-transaction rebuild must not change the " +
                                    "totalOpened count",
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
});
