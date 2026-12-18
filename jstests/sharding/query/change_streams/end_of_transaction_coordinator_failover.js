/**
 * Failover-during-commit end-to-end test for endOfTransaction.
 *
 * Unit-level tests cover the persistence round-trip and deterministic rehydration of a
 * transaction's endOfTransaction scope assignment. This test exercises the real end-to-end failover
 * path: a sharded collection has a low chunk on shard0 and a high chunk on shard1, so a transaction
 * that writes to both shards commits through two-phase commit with shard0 as the coordinator.
 *
 * The coordinator's primary is forced to step down while the commit is in flight, using the
 * hangBeforeSendingCommit failpoint with a skip count so it only engages on the second participant
 * commit dispatch. Because participant dispatches are asynchronous, the test waits until one
 * participant has durably written its commitTransaction oplog entry before stepping up the new
 * coordinator, so recovery is exercised against already-committed participant metadata. The
 * newly-elected primary must recover the persisted TransactionCoordinator state, recompute the same
 * scope assignment, and resume/complete the commit. The transaction must still commit successfully
 * overall, and the change stream must observe exactly one correctly-ordered endOfTransaction: a
 * retried commit is a no-op on an already-committed participant, so it does not produce a duplicate
 * event.
 *
 * @tags: [
 *   assumes_stable_shard_list,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   requires_fcv_91,
 *   requires_sharding,
 *   uses_change_streams,
 *   uses_multi_shard_transaction,
 *   uses_prepare_transaction,
 *   uses_transactions,
 * ]
 */

import {withFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {runCommitThroughMongosInParallelThread} from "jstests/sharding/libs/txn_two_phase_commit_util.js";
import {
    assertNoEventsAfterEndOfTransaction,
    ChangeStreamWatchMode,
    collectUntilSentinel,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";

// Skip before starting the cluster in configurations that cannot run this test: implicit v1 change
// streams (the 'showEndOfTransaction' option needs the v2 reader) and multiversion suites (the
// option does not exist on every binary). Whether the feature flag is enabled on all nodes can
// only be checked once the cluster is up; see the 'isEndOfTransactionUsable' check below.
if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

// Waits until one of the given participant shards has durably written the transaction's
// 'commitTransaction' oplog entry and returns that shard. This proves a participant actually
// committed, rather than merely having been asked to.
function waitForAnyParticipantCommit(shards, lsid, txnNumber) {
    let committingShard;
    assert.soon(
        () => {
            for (const shard of shards) {
                const entries = shard
                    .getDB("local")
                    .oplog.rs.find({"lsid.id": lsid.id, txnNumber, "o.commitTransaction": 1})
                    .toArray();
                if (entries.length > 0) {
                    assert.eq(1, entries.length, "expected exactly one commitTransaction entry", {
                        shardName: shard.shardName,
                        entries,
                    });
                    committingShard = shard;
                    return true;
                }
            }
            return false;
        },
        "timed out waiting for a participant to write its commitTransaction oplog entry",
        30 * 1000,
    );
    return committingShard;
}

describe("endOfTransaction coordinator failover mid-commit", function () {
    const collName = "coll";

    before(function () {
        // 'allowEndOfTransaction' only exists in the current binaries. The multiversion suites run
        // some shards (and the mongos) on older binaries that reject the parameter at startup, so
        // only pass it when the end-of-transaction feature is available; otherwise the test cases
        // below are skipped anyway.
        const eotParams = isShowEndOfTransactionChangeStreamOptionAvailable()
            ? {allowEndOfTransaction: true}
            : {};
        // A coordinator failover needs a secondary to fail over to. Use three nodes so majority
        // writes still succeed while one secondary is catching up; two-node sets made the setup
        // moveChunk flaky under CI load.
        this.st = new ShardingTest({
            shards: 2,
            rs: {
                nodes: 3,
                setParameter: {
                    ...eotParams,
                    writePeriodicNoops: true,
                    periodicNoopIntervalSecs: 1,
                },
            },
            other: {mongosOptions: {setParameter: {...eotParams}}},
        });
        this.st.rs0.awaitReplication();
        this.st.rs1.awaitReplication();
        this.db = this.st.s.getDB(jsTestName());
        const dbName = this.db.getName();
        assert.commandWorked(
            this.st.s.adminCommand({
                enableSharding: dbName,
                primaryShard: this.st.shard0.shardName,
            }),
        );

        const ns = `${dbName}.${collName}`;
        assert.commandWorked(this.db.createCollection(collName));
        assert.commandWorked(this.st.s.adminCommand({shardCollection: ns, key: {_id: 1}}));
        assert.commandWorked(this.st.s.adminCommand({split: ns, middle: {_id: 10}}));
        assert.commandWorked(
            this.st.s.adminCommand({
                moveChunk: ns,
                find: {_id: MinKey},
                to: this.st.shard0.shardName,
            }),
        );
        assert.commandWorked(
            this.st.s.adminCommand({moveChunk: ns, find: {_id: 10}, to: this.st.shard1.shardName}),
        );

        this.txnOptions = {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}};

        // A coordinator step-down with a prepared transaction in flight leaves transient
        // inconsistencies (e.g. the UUID-consistency check's cached shard connections) that
        // resolve once recovery completes; they are not relevant to what this test verifies.
        TestData.skipCheckingUUIDsConsistentAcrossCluster = true;
        TestData.skipCheckDBHashes = true;
    });

    after(function () {
        this.st.stop();
        TestData.skipCheckingUUIDsConsistentAcrossCluster = false;
        TestData.skipCheckDBHashes = false;
    });

    itWhenEndOfTransactionIsUsable(
        () => this.db,
        "recovers and completes a commit after the coordinator primary steps down mid-commit",
        function () {
            if (TestData.doesNotSupportGracefulUnplannedStepdown) {
                // TODO (SLS-1414): Enable failover testing once DSC supports electable standbys.
                jsTest.log.info(
                    "Skipping test: deployment does not support unplanned stepdown/failover",
                );
                return;
            }

            const dbName = this.db.getName();

            withChangeStreamTest(this.db, (cst) => {
                const collStream = cst.getChangeStream({
                    watchMode: ChangeStreamWatchMode.kCollection,
                    coll: collName,
                    options: {showExpandedEvents: true, showEndOfTransaction: "required"},
                });

                // _id 1 is on shard0. Since it is the transaction's first statement, shard0 becomes the
                // coordinator. _id 11 is on shard1.
                const txnInfo = withSession(this.st.s, (session) => {
                    const sessionColl = session.getDatabase(dbName)[collName];
                    session.startTransaction(this.txnOptions);
                    assert.commandWorked(sessionColl.insert({_id: 1, a: 0}));
                    assert.commandWorked(sessionColl.insert({_id: 11, a: 0}));

                    const lsid = session.getSessionId();
                    const txnNumber = session.getTxnNumber_forTesting();

                    const coordinatorPrimary = this.st.rs0.getPrimary();
                    let commitThread;
                    // Skip the first invocation (the first participant's commit dispatch) and hang on
                    // the second (the second participant's commit dispatch), i.e. while the commit is in
                    // flight. Releasing the fail point (when this callback returns) lets the hung
                    // dispatch proceed.
                    withFailPoint(
                        coordinatorPrimary,
                        "hangBeforeSendingCommit",
                        (hangFp) => {
                            commitThread = runCommitThroughMongosInParallelThread(
                                lsid,
                                txnNumber,
                                this.st.s.host,
                            );
                            commitThread.start();
                            hangFp.wait();

                            // hangBeforeSendingCommit fires before the commit command is actually
                            // sent, and the two participant dispatches run asynchronously. Skipping
                            // the first invocation therefore does not prove the first participant
                            // has committed. Wait until exactly one participant has durably written
                            // its commitTransaction oplog entry, so that recovery after the step-up
                            // is exercised against already-committed participant metadata. The other
                            // dispatch stays hung at the failpoint until this callback returns.
                            const committingShard = waitForAnyParticipantCommit(
                                [this.st.shard0, this.st.shard1],
                                lsid,
                                txnNumber,
                            );
                            jsTest.log.info("participant committed before coordinator step-up", {
                                shardName: committingShard.shardName,
                            });

                            // Simulate the coordinator's primary stepping down mid-commit.
                            const newCoordinatorPrimary = this.st.rs0.getSecondary();
                            this.st.rs0.stepUp(newCoordinatorPrimary, {
                                awaitWritablePrimary: false,
                                awaitReplicationBeforeStepUp: false,
                            });
                        },
                        {failPointMode: {skip: 1}},
                    );

                    // By the time hangBeforeSendingCommit fires, the coordinator has already durably
                    // written its commit decision, so the stepdown cannot turn it into an abort - but the
                    // forced stepdown can still interrupt the in-flight coordinateCommitTransaction RPC
                    // and surface an error to this specific commit attempt, even though the transaction
                    // is guaranteed to eventually commit. Unlike a genuine TransientTransactionError,
                    // that does not mean the whole transaction must be restarted: commitTransaction is
                    // idempotent for a given (lsid, txnNumber), so it is both correct and sufficient to
                    // just retry the bare commit command against the recovered coordinator.
                    let committed = false;
                    try {
                        commitThread.join();
                        committed = true;
                    } catch (e) {
                        jsTest.log.info(
                            "first commitTransaction attempt failed after coordinator failover; retrying " +
                                "commitTransaction with the same lsid/txnNumber",
                            {error: e.message},
                        );
                    }

                    if (!committed) {
                        assert.soon(() => {
                            const res = this.st.s.adminCommand({
                                commitTransaction: 1,
                                lsid: lsid,
                                txnNumber: NumberLong(txnNumber),
                                stmtId: NumberInt(0),
                                autocommit: false,
                            });
                            if (res.ok) {
                                return true;
                            }
                            jsTest.log.info(
                                "retrying commitTransaction after coordinator failover",
                                {
                                    res,
                                },
                            );
                            return false;
                        }, "failed to commit transaction after coordinator failover");
                    }

                    return {lsid, txnNumber};
                });

                const sentinelId = 9999;
                assert.commandWorked(this.db[collName].insert({_id: sentinelId}));
                const events = collectUntilSentinel(cst, collStream, collName, sentinelId);

                const isTxnEvent = (e) =>
                    e.hasOwnProperty("lsid") && bsonWoCompare(e.lsid.id, txnInfo.lsid.id) === 0;
                const txnEvents = events.filter(isTxnEvent);
                const numInserts = txnEvents.filter((e) => e.operationType === "insert").length;
                const numEot = txnEvents.filter(
                    (e) => e.operationType === "endOfTransaction",
                ).length;
                assert.eq(numInserts, 2, {msg: "not all transaction inserts observed", txnEvents});
                // A retried commit is a no-op on an already-committed participant, so a single stream
                // observes exactly one endOfTransaction.
                assert.eq(numEot, 1, {
                    msg: "expected exactly one endOfTransaction after failover",
                    txnEvents,
                });
                for (const e of txnEvents) {
                    assert.eq(e.txnNumber, txnInfo.txnNumber, {txnEvents});
                }
                assertNoEventsAfterEndOfTransaction(events);
            });
        },
    );
});
