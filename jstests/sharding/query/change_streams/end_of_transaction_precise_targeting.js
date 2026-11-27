/**
 * Correctness test for endOfTransaction under SPM-1941 precise shard targeting.
 *
 * A multi-shard transaction writes 'collA' (placed only on shard0) and 'collB' (placed only on
 * shard1). A collection-level change stream on 'collA' precisely targets ONLY shard0, and a stream
 * on 'collB' targets ONLY shard1 - each a strict subset of the transaction's shards. Both must still
 * receive exactly one correctly-ordered endOfTransaction, because each collection's endOfTransaction
 * is emitted once the shard that wrote it has committed, independent of which shard was the
 * transaction coordinator.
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

describe("endOfTransaction precise shard targeting", function () {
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
            shards: 2,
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

        // Place collA entirely on shard0 and collB entirely on shard1, so a collection stream on
        // each precisely targets exactly one (different) shard.
        for (const collName of [collAName, collBName, sentinelName]) {
            assert.commandWorked(this.db.createCollection(collName));
            assert.commandWorked(
                this.st.s.adminCommand({shardCollection: `${dbName}.${collName}`, key: {_id: 1}}),
            );
        }
        assert.commandWorked(
            this.st.s.adminCommand({
                moveChunk: `${dbName}.${collAName}`,
                find: {_id: MinKey},
                to: this.st.shard0.shardName,
            }),
        );
        assert.commandWorked(
            this.st.s.adminCommand({
                moveChunk: `${dbName}.${collBName}`,
                find: {_id: MinKey},
                to: this.st.shard1.shardName,
            }),
        );

        // Verify the placement precondition: collA only on shard0, collB only on shard1.
        const configDB = this.st.s.getDB("config");
        const shardsForColl = (collName) => {
            const uuid = configDB.collections.findOne({_id: `${dbName}.${collName}`}).uuid;
            return configDB.chunks.distinct("shard", {uuid});
        };
        assert.eq(shardsForColl(collAName), [this.st.shard0.shardName], "collA placement");
        assert.eq(shardsForColl(collBName), [this.st.shard1.shardName], "collB placement");

        this.txnOptions = {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}};
        this.sentinelId = 0;
    });

    after(function () {
        this.st.stop();
    });

    itWhenEndOfTransactionIsUsable(
        () => this.db,
        "delivers EOT to collection streams targeting a strict subset of the transaction's shards",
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
                    const clusterStream = adminCst.getChangeStream({
                        watchMode: ChangeStreamWatchMode.kCluster,
                        options: streamOptions,
                    });

                    // Multi-shard transaction: collA write lands on shard0, collB write lands on shard1.
                    const txnInfo = withSession(this.st.s, (session) => {
                        withTxnAndAutoRetryOnMongos(
                            session,
                            () => {
                                const sessionDb = session.getDatabase(this.db.getName());
                                assert.commandWorked(sessionDb[collAName].insert({_id: 1, a: 0}));
                                assert.commandWorked(sessionDb[collBName].insert({_id: 1, a: 0}));
                            },
                            this.txnOptions,
                        );
                        return {
                            lsid: session.getSessionId(),
                            txnNumber: session.getTxnNumber_forTesting(),
                        };
                    });

                    // Bound each stream with a sentinel insert into its own collection (collA/collB) and the
                    // whole-cluster stream with a sentinel on the sentinel collection.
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
                    const clusterEvents = collectUntilSentinel(
                        adminCst,
                        clusterStream,
                        sentinelName,
                        sid,
                    );

                    // Each collection stream (targeting only its single shard) gets exactly one EOT after
                    // its insert, and the cluster stream gets exactly one EOT after both inserts.
                    assertSingleTrailingEndOfTransaction(collAEvents, txnInfo);
                    assertSingleTrailingEndOfTransaction(collBEvents, txnInfo);
                    assertSingleTrailingEndOfTransaction(clusterEvents, txnInfo);
                });
            });
        },
    );
});
