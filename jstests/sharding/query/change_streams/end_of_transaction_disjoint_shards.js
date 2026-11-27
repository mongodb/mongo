/**
 * Correctness test for endOfTransaction ordering when a transaction touches two collections placed
 * on DISJOINT shard sets.
 *
 * Layout (4 shards): collA is spread across shard0+shard1, collB across shard2+shard3. A single
 * transaction writes to all four shards, so the transaction's participant shards differ between the
 * collection, database and cluster scopes. We verify that every scope (collA, collB, database,
 * cluster) receives exactly one endOfTransaction and that it follows all of that scope's events.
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

import {withTxnAndAutoRetryOnMongos} from "jstests/libs/auto_retry_transaction_in_sharding.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {
    assertSingleTrailingEndOfTransaction,
    ChangeStreamWatchMode,
    collectUntilSentinel,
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

describe("endOfTransaction disjoint multi-phase commit", function () {
    const collAName = "collA";
    const collBName = "collB";
    const sentinelName = "sentinel";

    before(function () {
        // 'allowEndOfTransaction' only exists in the current binaries. The multiversion suites run
        // some shards (and the mongos) on older binaries that reject the parameter at startup, so
        // only pass it when the end-of-transaction feature is available; otherwise the test cases
        // below are skipped anyway.
        const eotParams = isShowEndOfTransactionChangeStreamOptionAvailable()
            ? {allowEndOfTransaction: true}
            : {};
        this.st = new ShardingTest({
            shards: 4,
            rs: {
                nodes: 1,
                setParameter: {
                    ...eotParams,
                    writePeriodicNoops: true,
                    periodicNoopIntervalSecs: 1,
                },
            },
            other: {mongosOptions: {setParameter: {...eotParams}}},
        });
        this.db = this.st.s.getDB(jsTestName());
        const dbName = this.db.getName();
        assert.commandWorked(
            this.st.s.adminCommand({
                enableSharding: dbName,
                primaryShard: this.st.shard0.shardName,
            }),
        );

        const shardCollOnPair = (collName, shardLow, shardHigh) => {
            const ns = `${dbName}.${collName}`;
            assert.commandWorked(this.db.createCollection(collName));
            assert.commandWorked(this.st.s.adminCommand({shardCollection: ns, key: {_id: 1}}));
            assert.commandWorked(this.st.s.adminCommand({split: ns, middle: {_id: 10}}));
            assert.commandWorked(
                this.st.s.adminCommand({moveChunk: ns, find: {_id: MinKey}, to: shardLow}),
            );
            assert.commandWorked(
                this.st.s.adminCommand({moveChunk: ns, find: {_id: 10}, to: shardHigh}),
            );
        };
        // collA on shard0+shard1, collB on shard2+shard3 (disjoint shard sets).
        shardCollOnPair(collAName, this.st.shard0.shardName, this.st.shard1.shardName);
        shardCollOnPair(collBName, this.st.shard2.shardName, this.st.shard3.shardName);
        assert.commandWorked(this.db.createCollection(sentinelName));

        this.txnOptions = {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}};
        this.sentinelId = 0;
    });

    after(function () {
        this.st.stop();
    });

    itWhenEndOfTransactionIsUsable(
        () => this.db,
        "delivers exactly one correctly-ordered EOT to every scope across a 4-shard transaction",
        function () {
            const streamOptions = {showExpandedEvents: true, showEndOfTransaction: "required"};
            withChangeStreamTest(this.db, (cst) => {
                withChangeStreamTest(this.st.s.getDB("admin"), (adminCst) => {
                    const collAStream = cst.getChangeStream({
                        watchMode: ChangeStreamWatchMode.kCollection,
                        coll: collAName,
                        options: streamOptions,
                    });
                    const collBStream = cst.getChangeStream({
                        watchMode: ChangeStreamWatchMode.kCollection,
                        coll: collBName,
                        options: streamOptions,
                    });
                    const dbStream = cst.getChangeStream({
                        watchMode: ChangeStreamWatchMode.kDb,
                        options: streamOptions,
                    });
                    const clusterStream = adminCst.getChangeStream({
                        watchMode: ChangeStreamWatchMode.kCluster,
                        options: streamOptions,
                    });

                    // One transaction spanning all four shards: collA on shard0(_id 1) + shard1(_id 11),
                    // collB on shard2(_id 1) + shard3(_id 11).
                    const txnInfo = withSession(this.st.s, (session) => {
                        withTxnAndAutoRetryOnMongos(
                            session,
                            () => {
                                const sessionDb = session.getDatabase(this.db.getName());
                                assert.commandWorked(sessionDb[collAName].insert({_id: 1, a: 0}));
                                assert.commandWorked(sessionDb[collAName].insert({_id: 11, a: 0}));
                                assert.commandWorked(sessionDb[collBName].insert({_id: 1, a: 0}));
                                assert.commandWorked(sessionDb[collBName].insert({_id: 11, a: 0}));
                            },
                            this.txnOptions,
                        );
                        return {
                            lsid: session.getSessionId(),
                            txnNumber: session.getTxnNumber_forTesting(),
                        };
                    });

                    const sid = ++this.sentinelId;
                    assert.commandWorked(this.db[collAName].insert({_id: 1000 + sid}));
                    assert.commandWorked(this.db[collBName].insert({_id: 1000 + sid}));
                    assert.commandWorked(this.db[sentinelName].insert({_id: sid}));

                    const collAEvents = collectUntilSentinel(
                        cst,
                        collAStream,
                        collAName,
                        1000 + sid,
                    );
                    const collBEvents = collectUntilSentinel(
                        cst,
                        collBStream,
                        collBName,
                        1000 + sid,
                    );
                    const dbEvents = collectUntilSentinel(cst, dbStream, sentinelName, sid);
                    const clusterEvents = collectUntilSentinel(
                        adminCst,
                        clusterStream,
                        sentinelName,
                        sid,
                    );

                    // Per-collection streams see only their two inserts (from their shard pair) then one EOT.
                    assertSingleTrailingEndOfTransaction(collAEvents, {
                        ...txnInfo,
                        expectedInserts: 2,
                    });
                    assertSingleTrailingEndOfTransaction(collBEvents, {
                        ...txnInfo,
                        expectedInserts: 2,
                    });
                    // Database and cluster streams see all four inserts, then a single trailing EOT.
                    assertSingleTrailingEndOfTransaction(dbEvents, {
                        ...txnInfo,
                        expectedInserts: 4,
                    });
                    assertSingleTrailingEndOfTransaction(clusterEvents, {
                        ...txnInfo,
                        expectedInserts: 4,
                    });
                });
            });
        },
    );
});
