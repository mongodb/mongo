/**
 * Correctness test for endOfTransaction under concurrent chunk migrations.
 *
 * The design relies on the property that a shard holds its migration critical section until it has
 * written its commitTransaction oplog entry, so a collection/database cannot be moved off a shard
 * before that shard commits. Therefore a change stream can never miss the shard's commit entry from
 * which the endOfTransaction event is synthesized, even while migrations run.
 *
 * The watched collection has a fixed chunk on shard0 and a single migrated chunk that bounces
 * between the shards. Moving the migrated chunk off shard1 removes shard1's last watched chunk, i.e.
 * it removes shard1 from the stream's target set.
 *
 * The first case runs a background shell that bounces the migrated chunk between the shards while a
 * series of multi-shard transactions commit (each writes the watched collection's migrated chunk
 * and another collection on shard1 to stay multi-shard), and asserts that a collection-level change
 * stream receives exactly one correctly-ordered endOfTransaction for every committed transaction.
 *
 * The second case pins the interleaving. It holds a transaction's participant commit on shard1 with
 * the 'hangBeforeCommitingTxn' fail point and then migrates shard1's last watched chunk away. The
 * migration must block on the prepared transaction's locks (the donor's critical section cannot be
 * granted), so the chunk cannot leave shard1 until the commit is released; the stream must still
 * observe the transaction's events followed by exactly one endOfTransaction.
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
import {withFailPoint} from "jstests/libs/fail_point_util.js";
import {after, afterEach, before, beforeEach, describe} from "jstests/libs/mochalite.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {
    ChangeStreamWatchMode,
    collectUntilSentinel,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {ServerStatusMetrics} from "jstests/libs/query/change_stream_metrics_util.js";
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

describe("endOfTransaction migration safety", function () {
    const collName = "coll";
    const otherCollName = "otherColl";
    const sentinelName = "sentinel";
    const kNumTxns = 8;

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
        this.txnOptions = {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}};
    });

    after(function () {
        this.st.stop();
    });

    // The router's count of transactions completed without the records of a removed participant.
    // A missing leaf reads as 0 (not yet reported).
    function getCompletedWithRemovedShards(mongos) {
        const cs = ServerStatusMetrics.getCsMetrics(mongos.getDB("admin"));
        return (cs.endOfTransaction || {}).completedWithRemovedShards || 0;
    }

    beforeEach(function () {
        this.completedWithRemovedShardsBefore = getCompletedWithRemovedShards(this.st.s);

        // Start each case from a clean database and a known chunk placement.
        assert.commandWorked(this.db.dropDatabase());
        const dbName = this.db.getName();
        assert.commandWorked(
            this.st.s.adminCommand({
                enableSharding: dbName,
                primaryShard: this.st.shard0.shardName,
            }),
        );
        assert.commandWorked(this.db.createCollection(collName));
        assert.commandWorked(this.db.createCollection(otherCollName));
        assert.commandWorked(this.db.createCollection(sentinelName));

        // Two chunks: [MinKey,10) fixed on shard0 and [10,MaxKey) migrated between the shards.
        // Because shard1's only watched chunk is the migrated one, moving it off shard1 removes
        // shard1 from the watched collection's target set, exercising participant removal.
        const ns = `${dbName}.${collName}`;
        assert.commandWorked(this.st.s.adminCommand({shardCollection: ns, key: {_id: 1}}));
        assert.commandWorked(this.st.s.adminCommand({split: ns, middle: {_id: 10}}));
        assert.commandWorked(
            this.st.s.adminCommand({moveChunk: ns, find: {_id: 1}, to: this.st.shard0.shardName}),
        );
        assert.commandWorked(
            this.st.s.adminCommand({moveChunk: ns, find: {_id: 11}, to: this.st.shard1.shardName}),
        );

        // 'otherColl' is placed entirely on shard1 so a transaction that writes the watched
        // collection's migrated chunk stays multi-shard even after that chunk has been moved away.
        assert.commandWorked(
            this.st.s.adminCommand({
                shardCollection: `${dbName}.${otherCollName}`,
                key: {_id: 1},
            }),
        );
        assert.commandWorked(
            this.st.s.adminCommand({
                moveChunk: `${dbName}.${otherCollName}`,
                find: {_id: MinKey},
                to: this.st.shard1.shardName,
            }),
        );
    });

    afterEach(function () {
        // Migrations add shard1 to and remove it from the watched collection's target set, but no
        // shard ever leaves the cluster. A stream in ignoreRemovedShards mode (forced by the
        // 'sharding_change_streams_ignore_removed_shards' suite) must therefore never treat a
        // participant that is merely not targeted as removed and complete its transaction without
        // it. Outside that mode the counter does not move at all.
        assert.eq(
            getCompletedWithRemovedShards(this.st.s),
            this.completedWithRemovedShardsBefore,
            "a transaction was completed as if a participant shard had been removed",
        );
    });

    itWhenEndOfTransactionIsUsable(
        () => this.db,
        "delivers EOT for every transaction while chunks migrate concurrently",
        function () {
            const dbName = this.db.getName();
            const ns = `${dbName}.${collName}`;

            // Background shell bounces the [10,MaxKey) chunk between the two shards until told to
            // stop via the 'migration_control' collection. It records successful migrations and any
            // unexpected failures there, so the parent can verify that migration activity actually
            // overlapped the transaction workload instead of the test passing vacuously.
            assert.commandWorked(this.db.createCollection("migration_control"));
            assert.commandWorked(this.db.migration_control.insert({_id: "stop", value: false}));
            const shard0 = this.st.shard0.shardName;
            const shard1 = this.st.shard1.shardName;
            const migrator = startParallelShell(
                funWithArgs(
                    function (ns, dbName, shard0, shard1) {
                        const controlColl = db.getSiblingDB(dbName).migration_control;
                        // The watched chunk starts on shard1, so the first move targets shard0.
                        let target = shard0;
                        while (!controlColl.findOne({_id: "stop"}).value) {
                            const res = db.getSiblingDB("admin").runCommand({
                                moveChunk: ns,
                                find: {_id: 25},
                                to: target,
                            });
                            if (res.ok) {
                                controlColl.update(
                                    {_id: "state"},
                                    {$inc: {successes: 1}},
                                    {upsert: true},
                                );
                            } else {
                                controlColl.update(
                                    {_id: "state"},
                                    {$push: {failures: {code: res.code, errmsg: res.errmsg}}},
                                    {upsert: true},
                                );
                            }
                            target = target === shard1 ? shard0 : shard1;
                        }
                    },
                    ns,
                    dbName,
                    shard0,
                    shard1,
                ),
                this.st.s.port,
            );
            let migratorJoined = false;
            const stopMigrator = () => {
                if (migratorJoined) {
                    return;
                }
                assert.commandWorked(
                    this.db.migration_control.update({_id: "stop"}, {$set: {value: true}}),
                );
                migrator();
                migratorJoined = true;
            };

            withChangeStreamTest(this.db, (cst) => {
                try {
                    const collStream = cst.getChangeStream({
                        watchMode: ChangeStreamWatchMode.kCollection,
                        coll: collName,
                        options: {showExpandedEvents: true, showEndOfTransaction: "required"},
                    });

                    // Wait until the background migrator has completed a successful migration, so
                    // the transactions below actually run while migrations are happening rather than
                    // racing ahead of a shell that has not started yet.
                    const readMigrationState = () =>
                        this.db.migration_control.findOne({_id: "state"});
                    assert.soon(() => {
                        const state = readMigrationState();
                        return state && state.successes >= 1;
                    }, "the background migrator did not complete a successful migration");
                    const successesBeforeTxns = readMigrationState().successes;

                    // Each transaction uses unique doc ids so there are no duplicate-key retries:
                    // 'lowId' (< 10) is in the fixed chunk on shard0 and 'highId' (in [10,MaxKey)) is
                    // in the migrated chunk. The write to 'otherColl' on shard1 keeps the transaction
                    // multi-shard even when the migrated chunk (and therefore the watched collection's
                    // only chunk on shard1) has been moved to shard0. withTxnAndAutoRetryOnMongos
                    // transparently retries transactions aborted by concurrent migrations.
                    const txns = [];
                    for (let i = 0; i < kNumTxns; i++) {
                        const lowId = i; // < 10  => fixed chunk on shard0
                        const highId = 10 + i; // in [10, MaxKey) => migrated chunk
                        txns.push(
                            withSession(this.st.s, (session) => {
                                withTxnAndAutoRetryOnMongos(
                                    session,
                                    () => {
                                        const sessionDb = session.getDatabase(dbName);
                                        assert.commandWorked(
                                            sessionDb[collName].insert({_id: lowId, a: i}),
                                        );
                                        assert.commandWorked(
                                            sessionDb[collName].insert({_id: highId, a: i}),
                                        );
                                        assert.commandWorked(
                                            sessionDb[otherCollName].insert({_id: i, a: i}),
                                        );
                                    },
                                    this.txnOptions,
                                );
                                return {
                                    lsid: session.getSessionId(),
                                    txnNumber: session.getTxnNumber_forTesting(),
                                };
                            }),
                        );
                    }

                    // The scenario must actually have exercised concurrent migrations. Wait for the
                    // migration that overlaps the transaction workload to complete before stopping
                    // the migrator, so the overlap is not cut short.
                    assert.soon(
                        () => readMigrationState().successes > successesBeforeTxns,
                        "no migration completed while the transactions ran",
                    );

                    // Stop migrations, then drop a sentinel into the WATCHED collection so the
                    // collection-level stream reliably observes it as the bound.
                    stopMigrator();

                    // None of the migrations may have failed unexpectedly.
                    const migrationState = readMigrationState();
                    assert.eq(migrationState.failures || [], [], {
                        msg: "unexpected moveChunk failures",
                        migrationState,
                    });

                    const sentinelId = 9999;
                    assert.commandWorked(this.db[collName].insert({_id: sentinelId}));
                    const events = collectUntilSentinel(cst, collStream, collName, sentinelId);

                    // Every committed transaction must have produced exactly one endOfTransaction, ordered
                    // after all of the transaction's other events.
                    for (const {lsid, txnNumber} of txns) {
                        // Each iteration uses a distinct session, so the lsid alone identifies this
                        // transaction's events (only the committed attempt emits events). NB: match on the
                        // lsid via bsonWoCompare - NumberLong txnNumbers must not be compared with ===,
                        // which is object identity.
                        const isThisTxn = (e) =>
                            e.hasOwnProperty("lsid") && bsonWoCompare(e.lsid.id, lsid.id) === 0;
                        const txnEvents = events.filter(isThisTxn);
                        const firstEotIndex = events.findIndex(
                            (e) => isThisTxn(e) && e.operationType === "endOfTransaction",
                        );
                        assert.gte(firstEotIndex, 0, {
                            msg: "committed transaction produced no endOfTransaction",
                            txnNumber,
                            txnEvents,
                        });
                        assert.eq(
                            events.filter(
                                (e) => isThisTxn(e) && e.operationType === "endOfTransaction",
                            ).length,
                            1,
                            {
                                msg: "committed transaction produced more than one endOfTransaction",
                                txnNumber,
                                txnEvents,
                            },
                        );
                        // The transaction had two data inserts; both must precede the first EOT.
                        let insertsBeforeEot = 0;
                        for (let i = 0; i < firstEotIndex; i++) {
                            if (isThisTxn(events[i]) && events[i].operationType === "insert") {
                                ++insertsBeforeEot;
                            }
                        }
                        assert.eq(insertsBeforeEot, 2, {
                            msg: "not all inserts precede EOT",
                            txnNumber,
                            txnEvents,
                        });
                        // No non-EOT event of this transaction may appear after its EOT.
                        for (let i = firstEotIndex + 1; i < events.length; i++) {
                            if (isThisTxn(events[i])) {
                                assert.eq(events[i].operationType, "endOfTransaction", {
                                    msg: "non-EOT txn event after EOT",
                                    txnNumber,
                                    txnEvents,
                                });
                            }
                        }
                    }
                } finally {
                    stopMigrator();
                }
            });
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => this.db,
        "holds the last watched chunk on its donor until a hung commit completes",
        function () {
            const dbName = this.db.getName();
            const ns = `${dbName}.${collName}`;
            const shard1Primary = this.st.rs1.getPrimary();

            withChangeStreamTest(this.db, (cst) => {
                const collStream = cst.getChangeStream({
                    watchMode: ChangeStreamWatchMode.kCollection,
                    coll: collName,
                    options: {showExpandedEvents: true, showEndOfTransaction: "required"},
                });

                const txnInfo = withSession(this.st.s, (session) => {
                    const sessionColl = session.getDatabase(dbName)[collName];
                    session.startTransaction(this.txnOptions);
                    assert.commandWorked(sessionColl.insert({_id: 1, a: 0})); // fixed chunk on shard0
                    assert.commandWorked(sessionColl.insert({_id: 11, a: 0})); // migrated chunk on shard1

                    const lsid = session.getSessionId();
                    const txnNumber = session.getTxnNumber_forTesting();

                    let commitThread;
                    let moveChunkThread;

                    // Hold shard1's participant commit, so the transaction stays prepared on shard1
                    // and keeps holding the locks the migration's critical section needs.
                    withFailPoint(
                        shard1Primary,
                        "hangBeforeCommitingTxn",
                        (hangFp) => {
                            commitThread = runCommitThroughMongosInParallelThread(
                                lsid,
                                txnNumber,
                                this.st.s.host,
                            );
                            commitThread.start();
                            hangFp.wait();

                            // Migrate shard1's last watched chunk to shard0 while the commit is held.
                            moveChunkThread = new Thread(
                                function (host, ns, toShard) {
                                    const conn = new Mongo(host);
                                    return conn.adminCommand({
                                        moveChunk: ns,
                                        find: {_id: 11},
                                        to: toShard,
                                    });
                                },
                                this.st.s.host,
                                ns,
                                this.st.shard0.shardName,
                            );
                            moveChunkThread.start();

                            // The donor's critical section cannot be granted while the transaction
                            // is prepared, so the migration must be demonstrably blocked on shard1's
                            // lock instead of moving the chunk and dropping shard1 from the
                            // stream's target set.
                            assert.soon(() => {
                                if (moveChunkThread.hasFailed()) {
                                    // Rethrow the migration's error instead of polling forever.
                                    moveChunkThread.join();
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
                            }, "the migration did not block on the transaction's locks on shard1");

                            // The chunk cannot have left shard1 while the commit is held.
                            const uuid = this.st.s
                                .getDB("config")
                                .collections.findOne({_id: ns}).uuid;
                            const placement = this.st.s
                                .getDB("config")
                                .chunks.distinct("shard", {uuid});
                            assert(
                                placement.includes(this.st.shard1.shardName),
                                "the watched chunk left shard1 while the commit was held",
                                {placement},
                            );
                        },
                        {data: {uuid: lsid.id}},
                    );

                    // Releasing the fail point lets the commit proceed, unblocking the migration.
                    commitThread.join();
                    moveChunkThread.join();
                    assert.commandWorked(moveChunkThread.returnData());

                    return {lsid, txnNumber};
                });

                const sentinelId = 9999;
                assert.commandWorked(this.db[collName].insert({_id: sentinelId}));
                const events = collectUntilSentinel(cst, collStream, collName, sentinelId);

                // The stream must observe both transaction inserts followed by exactly one
                // endOfTransaction, even though shard1 left its target set when the migration
                // committed.
                const isTxnEvent = (e) =>
                    e.hasOwnProperty("lsid") && bsonWoCompare(e.lsid.id, txnInfo.lsid.id) === 0;
                assert.eq(
                    events.filter((e) => isTxnEvent(e) && e.operationType === "insert").length,
                    2,
                    {msg: "expected both transaction inserts", events},
                );
                const eotIndices = [];
                events.forEach((e, i) => {
                    if (isTxnEvent(e) && e.operationType === "endOfTransaction") {
                        eotIndices.push(i);
                    }
                });
                assert.eq(eotIndices.length, 1, {
                    msg: "expected exactly one endOfTransaction",
                    events,
                });
                const eotIndex = eotIndices[0];
                for (let i = 0; i < events.length; i++) {
                    if (i !== eotIndex && isTxnEvent(events[i])) {
                        assert.lt(i, eotIndex, {
                            msg: "transaction event after endOfTransaction",
                            events,
                        });
                    }
                }
            });
        },
    );
});
