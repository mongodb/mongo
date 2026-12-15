/**
 * Confirms that in 'ignoreRemovedShards' mode a transaction whose participant shard has been removed
 * from the cluster still completes best-effort: the router emits its 'endOfTransaction' event once
 * every participant that is still a cluster member has reported, instead of waiting for the removed
 * shard's record (which can never arrive) until the eviction delay expires.
 *
 * The test commits a cross-shard transaction on shard0 (coordinator) and shard1, removes shard1,
 * and then reads the history through a stream that starts before the transaction. The eviction
 * delay is raised far above the test's runtime, so receiving the event proves that it was produced
 * by the removed-shard completion predicate and not by luck of timing. The router's metrics confirm
 * it: the event counts as emitted and as completed with removed shards, and nothing is evicted.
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

import {after, before, describe} from "jstests/libs/mochalite.js";
import {
    ChangeStreamTest,
    getClusterTime,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {ServerStatusMetrics} from "jstests/libs/query/change_stream_metrics_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {removeShard} from "jstests/sharding/libs/remove_shard_util.js";

if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("end-of-transaction with a removed participant in ignoreRemovedShards mode", function () {
    const dbName = jsTestName();
    const collName = "coll";
    const ns = dbName + "." + collName;
    const kDelayParam = "internalChangeStreamEndOfTransactionEvictionDelaySeconds";

    let st;
    let mongos;
    let startAtOperationTime;
    let originalDelaySecs;

    before(function () {
        st = new ShardingTest({shards: 2, rs: {nodes: 1}});
        st.stopBalancer();
        mongos = st.s;

        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
        );
        // '_id: 100' lives on shard0 (the coordinator), '_id: 1' on shard1.
        assert.commandWorked(mongos.adminCommand({shardCollection: ns, key: {_id: 1}}));
        assert.commandWorked(mongos.adminCommand({split: ns, middle: {_id: 100}}));
        assert.commandWorked(
            mongos.adminCommand({moveChunk: ns, find: {_id: 0}, to: st.shard1.shardName}),
        );

        originalDelaySecs = assert.commandWorked(
            mongos.adminCommand({getParameter: 1, [kDelayParam]: 1}),
        )[kDelayParam];
        // Large enough that eviction cannot explain the event below.
        assert.commandWorked(mongos.adminCommand({setParameter: 1, [kDelayParam]: 3600}));

        startAtOperationTime = getClusterTime(mongos.getDB(dbName));
        commitCrossShardTransaction();

        // Drain shard1 by hand, then let the balancer run so that the removal can complete.
        assert.commandWorked(
            mongos.adminCommand({moveChunk: ns, find: {_id: 0}, to: st.shard0.shardName}),
        );
        st.startBalancer();
        removeShard(st, st.shard1.shardName);
        st.stopBalancer();
    });

    after(function () {
        assert.commandWorked(
            mongos.adminCommand({setParameter: 1, [kDelayParam]: originalDelaySecs}),
        );
        st.stop();
    });

    function commitCrossShardTransaction() {
        withSession(mongos, (session) => {
            const lsid = session.getSessionId();
            const sessionDb = session.getDatabase(dbName);
            const txnNumber = NumberLong(1);
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    assert.commandWorked(
                        sessionDb.runCommand({
                            insert: collName,
                            documents: [{_id: 100}],
                            lsid,
                            txnNumber,
                            startTransaction: true,
                            autocommit: false,
                            readConcern: {level: "snapshot"},
                        }),
                    );
                    assert.commandWorked(
                        sessionDb.runCommand({
                            insert: collName,
                            documents: [{_id: 1}],
                            lsid,
                            txnNumber,
                            autocommit: false,
                        }),
                    );
                    assert.commandWorked(
                        mongos
                            .getDB("admin")
                            .runCommand({commitTransaction: 1, lsid, txnNumber, autocommit: false}),
                    );
                },
            );
        });
    }

    // The router's end-of-transaction counters. Missing leaves read as 0 (not yet reported).
    function getEotCounters() {
        const cs = ServerStatusMetrics.getCsMetrics(mongos.getDB("admin"));
        const eot = cs.endOfTransaction || {};
        return {
            emitted: ((cs.event || {}).endOfTransaction || {}).emitted || 0,
            completedWithRemovedShards: eot.completedWithRemovedShards || 0,
            evicted: ((eot.synthesis || {}).transactions || {}).evictedEntries || 0,
        };
    }

    function runStream(showEndOfTransaction) {
        // Nothing else reads change streams on this cluster, and the stream replays one
        // transaction, so the deltas are exact. They are not 'gte' checks: unlike an eviction, a
        // removed participant cannot send a late record that would create (and count) a second
        // entry for the same transaction.
        const before = getEotCounters();
        withChangeStreamTest(mongos.getDB(dbName), (cst) => {
            const cursor = cst.startWatchingChanges({
                pipeline: [
                    {
                        $changeStream: {
                            ignoreRemovedShards: true,
                            showEndOfTransaction,
                            startAtOperationTime,
                        },
                    },
                ],
                collection: collName,
            });

            // Only shard0's insert survives, followed by the best-effort endOfTransaction event.
            const events = cst.getNextChanges(cursor, 2);
            assert.eq(events[0].operationType, "insert", {events});
            assert.eq(events[0].documentKey._id, 100, {events});
            assert.eq(events[1].operationType, "endOfTransaction", {events});
            cst.assertNoChange(cursor);
        });

        const after = getEotCounters();
        assert.eq(after.emitted, before.emitted + 1, "one endOfTransaction event was emitted", {
            before,
            after,
        });
        assert.eq(
            after.completedWithRemovedShards,
            before.completedWithRemovedShards + 1,
            "the event was completed without the removed participant",
            {before, after},
        );
        assert.eq(
            after.evicted,
            before.evicted,
            "a transaction completed by removal is not an eviction",
            {before, after},
        );
    }

    // Strict mode does not paper over a removed participant: the stream fails instead of emitting a
    // partial event. 'ignoreRemovedShards: false' is explicit so that suites that force the mode on
    // streams without the option leave this one alone.
    for (const showEndOfTransaction of ["required", "whenAvailable"]) {
        itWhenEndOfTransactionIsUsable(
            () => mongos.getDB(dbName),
            `a strict-mode ${showEndOfTransaction} stream fails instead of emitting the event`,
            function () {
                // Runs inside the ChangeStreamTest fixture: suites that load the
                // 'require_change_stream_test_fixture.js' override reject a raw '$changeStream'
                // aggregate command made from anywhere else.
                //
                // The stream cannot even be opened, as its placement includes a removed shard.
                ChangeStreamTest.assertChangeStreamThrowsCode({
                    db: mongos.getDB(dbName),
                    collName,
                    pipeline: [
                        {
                            $changeStream: {
                                ignoreRemovedShards: false,
                                showEndOfTransaction,
                                startAtOperationTime,
                            },
                        },
                    ],
                    expectedCode: ErrorCodes.ShardRemovedError,
                });
            },
        );
    }

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "a required stream emits the event without the removed participant",
        function () {
            runStream("required");
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "a whenAvailable stream emits the event without the removed participant",
        function () {
            runStream("whenAvailable");
        },
    );
});
