/**
 * Confirms that a router (mongos) getMore that transparently rebuilds an end-of-transaction change
 * stream does not double count the stream in $queryStats.
 *
 * When a change stream opens during the commit span of a multi-shard transaction, the router raises
 * the internal 'ChangeStreamEndOfTransactionBackfillRequired' kickback and rebuilds the stream from
 * the commit floor under the same cursor id. The rebuild runs a nested aggregate on the getMore's
 * OperationContext and creates a replacement cursor. That nested aggregate must not register a query
 * stats key: the replacement cursor would otherwise capture it, and when the stream is later disposed
 * the key would drive a full write of the cursor's cumulative metrics (which already include the
 * original cursor's metrics moved over by the rebuild), double counting the stream.
 *
 * This test drives two transactions that straddle the stream's start point (so the stream performs a
 * backfill rebuild), drains the stream, closes it, and asserts that the stream's $queryStats entry
 * reports exactly the events the client observed - not a doubled count.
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
import {
    getLatestQueryStatsEntry,
    getQueryExecMetrics,
} from "jstests/libs/query/query_stats_utils.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

// Skip before starting the cluster in configurations that cannot run this test: implicit v1 change
// streams (the 'showEndOfTransaction' option needs the v2 reader) and multiversion suites (the
// option does not exist on every binary). Whether the feature flag is enabled on all nodes can
// only be checked once the cluster is up; see the 'isEndOfTransactionUsable' check below.
if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("endOfTransaction backfill rebuild query stats", function () {
    const dbA = jsTestName() + "_a"; // pinned to shard0
    const dbB = jsTestName() + "_b"; // pinned to shard1
    const collName = "coll";
    const collNameClose = "coll_close";
    const collNameBatch = "coll_batch";

    let st;
    let mongos;

    before(function () {
        // Periodic noops advance each shard's high water mark, which a whole-cluster change stream
        // (as exercised below) needs before it will return events. Query stats are sampled in at
        // 100% so the stream's entry is always recorded.
        st = new ShardingTest({
            shards: 2,
            rs: {nodes: 1, setParameter: {periodicNoopIntervalSecs: 1, writePeriodicNoops: true}},
            mongosOptions: {
                setParameter: {
                    internalQueryStatsSampleRate: 1,
                    internalQueryStatsWriteCmdSampleRate: 0,
                },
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
            assert.commandWorked(
                mongos.getDB(dbName).getCollection(collNameClose).insertOne({_id: 0}),
            );
            assert.commandWorked(
                mongos.getDB(dbName).getCollection(collNameBatch).insertOne({_id: 0}),
            );
        }
    });

    after(function () {
        st.stop();
    });

    // Returns the change stream's $queryStats entry, keyed by the cluster-stream namespace.
    function getChangeStreamEntry() {
        return getLatestQueryStatsEntry(mongos, {
            collName: "$cmd.aggregate",
            extraMatch: {"key.queryShape.pipeline.0.$changeStream": {$exists: true}},
        });
    }

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "does not double count a rebuilt stream in $queryStats",
        function () {
            withTwoStraddlingTransactions(
                2,
                collName,
                (cst, cursor, getMoreColl, release) => {
                    release();

                    // Drain the rebuilt stream. Every event the client receives is counted, starting
                    // with the initial aggregate batch.
                    let observed = cursor.firstBatch.length;
                    assert.soon(() => {
                        const res = mongos.getDB("admin").runCommand({
                            getMore: cursor.id,
                            collection: getMoreColl,
                            batchSize: 1,
                        });
                        assert(res.ok === 1, "getMore failed during a backfill rebuild", {res});
                        observed += res.cursor.nextBatch.length;
                        // Both transactions' inserts plus their endOfTransaction events, with a
                        // margin, so the stream has definitely been rebuilt and drained.
                        return observed >= 4;
                    }, "the rebuilt stream must deliver the backfilled events");

                    // Close the stream so the cursor's disposal is recorded.
                    assert.commandWorked(
                        mongos.getDB("admin").runCommand({
                            killCursors: "$cmd.aggregate",
                            cursors: [cursor.id],
                        }),
                    );

                    // The stream's $queryStats entry must report exactly the events the client observed.
                    // Before the fix the replacement cursor retained the nested aggregate's query stats
                    // key, so disposing it wrote the cursor's cumulative metrics a second time and the
                    // entry reported a doubled 'docsReturned'.
                    const entry = getChangeStreamEntry();
                    assert.eq(
                        getQueryExecMetrics(entry.metrics).docsReturned.sum,
                        observed,
                        "the rebuilt stream's $queryStats entry double counts docsReturned",
                        {observed, metrics: entry.metrics},
                    );
                },
                {mongos, st, dbA, dbB},
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "records the getMore in $queryStats when the rebuilt stream closes without a cursor",
        function () {
            // Force the rebuild to register no replacement cursor, so the rebuilt stream closes the
            // logical stream and there is no cursor left to record the triggering getMore's query
            // stats from.
            withTwoStraddlingTransactions(
                2,
                collNameClose,
                (cst, cursor, getMoreColl, release) => {
                    const execCountBefore = getChangeStreamEntry().metrics.execCount;
                    let numGetMores = 0;
                    withFailPoint(
                        mongos,
                        "failEndOfTransactionBackfillRebuildNoCursor",
                        () => {
                            release();
                            let res;
                            assert.soon(
                                () => {
                                    res = mongos.getDB("admin").runCommand({
                                        getMore: cursor.id,
                                        collection: getMoreColl,
                                        batchSize: 1,
                                    });
                                    numGetMores++;
                                    assert.eq(res.ok, 1, "getMore failed", {res});
                                    return res.cursor.id == 0;
                                },
                                "the rebuilt stream did not close without a cursor",
                                {res},
                            );
                        },
                        {failPointMode: "alwaysOn"},
                    );

                    // Every getMore on the stream records query stats, including the one that closed the
                    // rebuilt stream. Without the fix that closing getMore is dropped, so the entry
                    // would be one short. The extra +2 accounts for the fixture's stream setup
                    // (the initial aggregate and the first getMore it performs).
                    assert.eq(
                        getChangeStreamEntry().metrics.execCount,
                        execCountBefore + numGetMores + 2,
                        "the getMore that closed the rebuilt stream was not recorded in $queryStats",
                    );
                },
                {mongos, st, dbA, dbB},
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "does not return a batch whose resume token precedes its events when the rebuilt stream " +
            "closes without a cursor",
        function () {
            withTwoStraddlingTransactions(
                2,
                collNameBatch,
                (cst, cursor, getMoreColl, release) => {
                    withFailPoint(
                        mongos,
                        "failEndOfTransactionBackfillRebuildNoCursor",
                        () => {
                            // Emit a plain event so a batch is built before the straddling transaction's
                            // control event raises the backfill kickback. Without the fix the closing
                            // getMore returns this event with the rebuilt stream's post-batch resume
                            // token, which sorts before it.
                            assert.commandWorked(
                                mongos
                                    .getDB(dbA)
                                    .getCollection(collNameBatch)
                                    .insertOne({probe: 1}),
                            );
                            release();

                            let finalRes = null;
                            assert.soon(() => {
                                const res = mongos.getDB("admin").runCommand({
                                    getMore: cursor.id,
                                    collection: getMoreColl,
                                    batchSize: 100,
                                });
                                assert.eq(res.ok, 1, "getMore failed", {res});
                                if (res.cursor.id == 0) {
                                    finalRes = res;
                                    return true;
                                }
                                return false;
                            }, "the rebuilt stream did not close without a cursor");

                            // The getMore that closed the rebuilt stream must not return a batch: its
                            // events were fetched before the rebuild, so they carry a resume token that
                            // sorts before the rebuilt stream's post-batch resume token. Returning them
                            // would make the consumer re-read them on resume.
                            assert.eq(
                                finalRes.cursor.nextBatch.length,
                                0,
                                "the getMore that closed the rebuilt stream returned a batch whose " +
                                    "events precede its post-batch resume token",
                                {finalRes},
                            );
                        },
                        {failPointMode: "alwaysOn"},
                    );
                },
                {mongos, st, dbA, dbB},
            );
        },
    );
});
