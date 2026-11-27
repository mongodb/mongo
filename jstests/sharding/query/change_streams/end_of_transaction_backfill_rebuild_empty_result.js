/**
 * Confirms that a router (mongos) change stream ends cleanly when its transparent end-of-transaction
 * rebuild comes back as an empty, already-closed result.
 *
 * The rebuild runs a nested aggregate on the getMore's OperationContext. When the rebuilt namespace
 * or shard is gone, that aggregate returns an empty cursor with id 0 and no post-batch resume token
 * ('_parseQueryStatsAndReturnEmptyResult'). The getMore must close the logical stream cleanly rather
 * than fail with an internal assertion that a change-stream response always carries a token.
 *
 * The 'failEndOfTransactionBackfillRebuildEmptyResult' fail point makes the nested rebuild return
 * such an empty result, and 'changeStreamEndOfTransactionForceBackfill' makes a single command
 * rebuild on every accounting control event, so the test does not need to construct a real commit
 * span.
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
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

// Skip before starting the cluster in configurations that cannot run this test: implicit v1 change
// streams (the 'showEndOfTransaction' option needs the v2 reader) and multiversion suites (the
// option does not exist on every binary). Whether the feature flag is enabled on all nodes can
// only be checked once the cluster is up; see the 'isEndOfTransactionUsable' check below.
if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("endOfTransaction backfill rebuild that comes back empty", function () {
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
        for (const dbName of [dbA, dbB]) {
            assert.commandWorked(mongos.getDB(dbName).getCollection(collName).insertOne({_id: 0}));
        }
    });

    after(function () {
        st.stop();
    });

    // Runs a coordinated (multi-shard) transaction that inserts one document into 'coll' on each
    // shard, so it commits through two-phase commit and produces an accounting control event.
    function runShardedTransaction(id) {
        withSession(mongos, (session) => {
            session.startTransaction({
                readConcern: {level: "snapshot"},
                writeConcern: {w: "majority"},
            });
            for (const dbName of [dbA, dbB]) {
                assert.commandWorked(
                    session.getDatabase(dbName).getCollection(collName).insertOne({_id: id}),
                );
            }
            assert.commandWorked(session.commitTransaction_forTesting());
        });
    }

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "closes the stream cleanly when the rebuilt stream comes back empty",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    withChangeStreamTest(mongos.getDB("admin"), (cst) => {
                        const cursor = cst.startWatchingAllChangesForCluster(
                            {cursor: {batchSize: 1}},
                            {showEndOfTransaction: "required"},
                        );
                        const getMoreColl = cursor.ns.substring(cursor.ns.indexOf(".") + 1);

                        withFailPoint(mongos, "changeStreamEndOfTransactionForceBackfill", () => {
                            withFailPoint(
                                mongos,
                                "failEndOfTransactionBackfillRebuildEmptyResult",
                                () => {
                                    runShardedTransaction("empty");

                                    assert.soon(() => {
                                        const res = mongos.getDB("admin").runCommand({
                                            getMore: cursor.id,
                                            collection: getMoreColl,
                                            batchSize: 1,
                                        });
                                        assert.eq(
                                            res.ok,
                                            1,
                                            "the getMore failed instead of closing the stream",
                                            {res},
                                        );
                                        return res.cursor.id == 0;
                                    }, "the rebuilt stream did not close");
                                },
                            );
                        });
                    });
                },
            );
        },
    );
});
