/**
 * Correctness test that a concurrent collection DDL (rename or drop) is ordered after a multi-shard
 * transaction's endOfTransaction.
 *
 * A transaction writes to a sharded collection on two shards. Its commit is forced to hang on one
 * participant shard (shard1) with 'hangBeforeCommitingTxn', which keeps the transaction's locks on
 * that shard held. While the commit is hung, the collection is renamed (or dropped) concurrently.
 * The DDL must block on the transaction's locks until the commit completes on all shards.
 *
 * The collection-level change stream is opened with 'showEndOfTransaction: required' and
 * 'showExpandedEvents: true', so it observes the full transactional sequence (both inserts and the
 * synthesized endOfTransaction) followed by the DDL event and the invalidate that the DDL raises.
 *
 * @tags: [
 *   assumes_balancer_off,
 *   do_not_run_in_whole_cluster_passthrough,
 *   do_not_run_in_whole_db_passthrough,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   requires_fcv_90,
 *   requires_sharding,
 *   uses_change_streams,
 *   uses_multi_shard_transaction,
 *   uses_prepare_transaction,
 *   uses_transactions,
 * ]
 */

import {withFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, beforeEach, describe} from "jstests/libs/mochalite.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {
    ChangeStreamWatchMode,
    collectUntilInvalidate,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {runCommitThroughMongosInParallelThread} from "jstests/sharding/libs/txn_two_phase_commit_util.js";

// Skip before starting the cluster in configurations that cannot run this test: implicit v1 change
// streams (the 'showEndOfTransaction' option needs the v2 reader) and multiversion suites (the
// option does not exist on every binary). Whether the feature flag is enabled on all nodes can
// only be checked once the cluster is up; see the 'isEndOfTransactionUsable' check below.
if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

const dbName = jsTestName();
const collName = "coll";
const collRenamedName = "coll_renamed";
const txnOptions = {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}};

let st;

// Shards 'coll' with one chunk on shard0 and one on shard1, so a transaction that writes _id 1 and
// _id 11 spans both shards.
function setUpShardedCollection() {
    const ns = `${dbName}.${collName}`;
    assert.commandWorked(
        st.s.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
    );
    assert.commandWorked(st.s.adminCommand({shardCollection: ns, key: {_id: 1}}));
    assert.commandWorked(st.s.adminCommand({split: ns, middle: {_id: 10}}));
    assert.commandWorked(
        st.s.adminCommand({moveChunk: ns, find: {_id: MinKey}, to: st.shard0.shardName}),
    );
    assert.commandWorked(
        st.s.adminCommand({moveChunk: ns, find: {_id: 10}, to: st.shard1.shardName}),
    );
}

// Runs the scenario: a multi-shard transaction whose commit hangs on shard1 while a DDL runs
// concurrently, then asserts that the change stream observes the full transactional sequence before
// the DDL event and its invalidate.
function runDdlOrderingTest({ddlDbName, ddlCommand, expectedDdlEvent}) {
    withChangeStreamTest(st.s.getDB(dbName), (cst) => {
        const cursor = cst.getChangeStream({
            watchMode: ChangeStreamWatchMode.kCollection,
            coll: collName,
            options: {showExpandedEvents: true, showEndOfTransaction: "required"},
        });

        const shard1Primary = st.rs1.getPrimary();

        const txnInfo = withSession(st.s, (session) => {
            const sessionColl = session.getDatabase(dbName)[collName];
            session.startTransaction(txnOptions);
            assert.commandWorked(sessionColl.insert({_id: 1, a: 0})); // shard0
            assert.commandWorked(sessionColl.insert({_id: 11, a: 0})); // shard1

            const lsid = session.getSessionId();
            const txnNumber = session.getTxnNumber_forTesting();

            let commitThread;
            let ddlThread;

            // Hang shard1's commit so the transaction keeps holding its locks on that shard.
            withFailPoint(
                shard1Primary,
                "hangBeforeCommitingTxn",
                (hangFp) => {
                    commitThread = runCommitThroughMongosInParallelThread(
                        lsid,
                        txnNumber,
                        st.s.host,
                    );
                    commitThread.start();
                    hangFp.wait();

                    // The transaction is now mid-commit with shard1's locks held. Issue the DDL
                    // concurrently; it must block until the commit completes on all shards.
                    ddlThread = new Thread(
                        function (host, ddlDbName, command) {
                            const conn = new Mongo(host);
                            return conn.getDB(ddlDbName).runCommand(command);
                        },
                        st.s.host,
                        ddlDbName,
                        ddlCommand,
                    );
                    ddlThread.start();

                    // The transaction's commit is hung on shard1, so shard1 is the shard whose
                    // locks the DDL must wait on. Wait until the DDL is demonstrably blocked on a
                    // lock there before releasing the commit failpoint; otherwise the failpoint
                    // could be released before the DDL reaches the conflicting lock, and the
                    // blocked-DDL interleaving would go untested. Only shard1 is inspected: the
                    // transaction's commit on shard0 has already completed, so an operation
                    // observed there would not prove that the DDL is blocked. The blocked
                    // participant-block worker runs on a clientless thread, so it is only visible
                    // through the $currentOp aggregation stage.
                    assert.soon(() => {
                        if (ddlThread.hasFailed()) {
                            // Rethrow the DDL's error instead of polling forever.
                            ddlThread.join();
                        }
                        const waiting = shard1Primary
                            .getDB("admin")
                            .aggregate([
                                {
                                    $currentOp: {
                                        allUsers: true,
                                        idleConnections: true,
                                        localOps: true,
                                    },
                                },
                                {$match: {waitingForLock: true}},
                            ])
                            .toArray();
                        return waiting.length > 0;
                    }, "the DDL did not block on the transaction's locks on shard1");
                },
                {data: {uuid: lsid.id}},
            );

            // The fail point is off: the commit proceeds on shard1, unblocking the DDL.
            commitThread.join();
            ddlThread.join();
            assert.commandWorked(ddlThread.returnData());

            return {lsid, txnNumber};
        });

        const events = collectUntilInvalidate(cst, cursor);

        const isTxnEvent = (e) =>
            e.hasOwnProperty("lsid") && bsonWoCompare(e.lsid.id, txnInfo.lsid.id) === 0;
        const inserts = events.filter((e) => isTxnEvent(e) && e.operationType === "insert");
        const eotIndices = [];
        events.forEach((e, i) => {
            if (isTxnEvent(e) && e.operationType === "endOfTransaction") {
                eotIndices.push(i);
            }
        });
        const ddlIndex = events.findIndex(
            (e) => e.operationType === expectedDdlEvent.operationType,
        );
        const invalidateIndex = events.findIndex((e) => e.operationType === "invalidate");

        assert.eq(inserts.length, 2, {msg: "expected both transaction inserts", events});
        assert.eq(eotIndices.length, 1, {msg: "expected exactly one endOfTransaction", events});
        assert.gte(ddlIndex, 0, {msg: "missing DDL event", events});
        assert.gte(invalidateIndex, 0, {msg: "missing invalidate event", events});

        // Every transaction event must precede the DDL event, which must precede the invalidate.
        // The endOfTransaction must additionally be the trailing transaction event, so every
        // non-EOT transaction event (the two inserts) must precede it.
        const eotIndex = eotIndices[0];
        for (let i = 0; i < events.length; i++) {
            if (!isTxnEvent(events[i])) {
                continue;
            }
            assert.lt(i, ddlIndex, {msg: "transaction event ordered after the DDL", events});
            if (i !== eotIndex) {
                assert.lt(i, eotIndex, {
                    msg: "non-endOfTransaction transaction event ordered after the endOfTransaction",
                    events,
                });
            }
        }
        assert.lt(eotIndex, ddlIndex, {msg: "endOfTransaction not before the DDL", events});
        assert.lt(ddlIndex, invalidateIndex, {msg: "DDL not before the invalidate", events});

        // The DDL event describes the rename/drop of the watched collection.
        const ddlEvent = events[ddlIndex];
        assert.eq(ddlEvent.ns, expectedDdlEvent.ns, {ddlEvent});
        if (expectedDdlEvent.to) {
            assert.eq(ddlEvent.to, expectedDdlEvent.to, {ddlEvent});
        }

        // The invalidate is the final event.
        assert.eq(invalidateIndex, events.length - 1, {
            msg: "the invalidate must be the final event",
            events,
        });
    });
}

describe("endOfTransaction ordering across concurrent DDL", function () {
    before(function () {
        // 'allowEndOfTransaction' only exists in the current binaries. The multiversion suites run
        // some shards (and the mongos) on older binaries that reject the parameter at startup, so
        // only pass it when the end-of-transaction feature is available; otherwise the test cases
        // below are skipped anyway.
        const eotParams = isShowEndOfTransactionChangeStreamOptionAvailable()
            ? {allowEndOfTransaction: true}
            : {};
        st = new ShardingTest({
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
        st.stopBalancer();
    });

    after(function () {
        st.stop();
    });

    beforeEach(function () {
        // Start each case from a clean database so the previous case's rename/drop does not leak.
        assert.commandWorked(st.s.getDB(dbName).dropDatabase());
        setUpShardedCollection();
    });

    itWhenEndOfTransactionIsUsable(
        () => st.s.getDB(dbName),
        "orders a concurrent collection rename after the transaction's endOfTransaction",
        function () {
            runDdlOrderingTest({
                ddlDbName: "admin",
                ddlCommand: {
                    renameCollection: `${dbName}.${collName}`,
                    to: `${dbName}.${collRenamedName}`,
                    writeConcern: {w: "majority"},
                },
                expectedDdlEvent: {
                    operationType: "rename",
                    ns: {db: dbName, coll: collName},
                    to: {db: dbName, coll: collRenamedName},
                },
            });
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => st.s.getDB(dbName),
        "orders a concurrent collection drop after the transaction's endOfTransaction",
        function () {
            runDdlOrderingTest({
                ddlDbName: dbName,
                ddlCommand: {drop: collName, writeConcern: {w: "majority"}},
                expectedDdlEvent: {operationType: "drop", ns: {db: dbName, coll: collName}},
            });
        },
    );
});
