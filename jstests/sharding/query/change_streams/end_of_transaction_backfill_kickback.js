/**
 * Confirms that a router (mongos) change stream transparently rebuilds itself when it opens during
 * the commit span of a multi-shard transaction.
 *
 * A coordinated multi-shard transaction commits through two-phase commit: each write-participant
 * shard writes its own 'commitTransaction' oplog entry carrying the 'endOfTransactionScopes'
 * accounting metadata. If a change stream starts scanning after the transaction's commit floor but
 * before one of its commit entries is written, the router cannot reconstruct the observed
 * participant set. It raises the internal 'ChangeStreamEndOfTransactionBackfillRequired' kickback,
 * catches it outside the pipeline, closes the cursor and re-opens the stream from the commit floor,
 * preserving the cursor id the consumer already knows.
 *
 * This test hangs the watched shard's prepared commit with 'hangBeforeCommitingTxn', opens the
 * stream while the commit is pending, then releases the commit. The stream must deliver the
 * transaction's event and its 'endOfTransaction' event without the consumer observing a rebuild.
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
import {configureFailPoint, withFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {
    advanceClusterTime,
    assertChangeStreamEventEq,
    collectUntilSentinel,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    startCommitSpanTransaction,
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

describe("endOfTransaction backfill kickback", function () {
    const dbA = jsTestName() + "_a"; // pinned to shard0
    const dbB = jsTestName() + "_b"; // pinned to shard1
    const collName = "coll";
    const collNameStartPoint = "coll_start_point";
    const collNamePbrt = "coll_pbrt";
    const collNameResume = "coll_resume";
    const collNameCap = "coll_cap";
    const collNameStash = "coll_stash";
    const collNameTwoRebuilds = "coll_two_rebuilds";
    const collNameAwaitData = "coll_await_data";
    const collNameOpKey = "coll_op_key";

    let st;
    let mongos;
    let shard0Name;
    let shard1Name;

    /**
     * Runs a coordinated (multi-shard) transaction that inserts one document with '_id: id' into
     * 'coll' on each shard, so it commits through two-phase commit.
     */
    function runShardedTransaction(coll, id) {
        withSession(mongos, (session) => {
            withTxnAndAutoRetryOnMongos(
                session,
                () => {
                    for (const dbName of [dbA, dbB]) {
                        assert.commandWorked(
                            session.getDatabase(dbName).getCollection(coll).insertOne({_id: id}),
                        );
                    }
                },
                {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}},
            );
        });
    }

    /**
     * Starts a background thread that runs a coordinated multi-shard transaction writing one
     * document with '_id: id' into 'coll' on each shard, and hangs its commit on 'shardToHangHost'
     * until the 'hangBeforeCommitingTxn' fail point is turned off. The thread targets the fail point
     * at its own session, so exactly its transaction hangs.
     */
    function startHungShardedTransaction(coll, id, shardToHangHost) {
        const txnThread = new Thread(
            function (mongosHost, dbA, dbB, coll, shardHost, id) {
                const conn = new Mongo(mongosHost);
                const session = conn.startSession({causalConsistency: false});
                assert.commandWorked(
                    new Mongo(shardHost).getDB("admin").runCommand({
                        configureFailPoint: "hangBeforeCommitingTxn",
                        mode: "alwaysOn",
                        data: {uuid: session.getSessionId().id},
                    }),
                );
                session.startTransaction({
                    readConcern: {level: "snapshot"},
                    writeConcern: {w: "majority"},
                });
                for (const dbName of [dbA, dbB]) {
                    assert.commandWorked(
                        session.getDatabase(dbName).getCollection(coll).insertOne({_id: id}),
                    );
                }
                // Hangs on the target shard until the fail point is turned off.
                assert.commandWorked(session.commitTransaction_forTesting());
                session.endSession();
            },
            mongos.host,
            dbA,
            dbB,
            coll,
            shardToHangHost,
            id,
        );
        txnThread.start();
        return txnThread;
    }

    // Waits until 'shard' has entered the 'hangBeforeCommitingTxn' fail point once.
    function waitForHungCommit(shard) {
        assert.commandWorked(
            shard.getDB("admin").runCommand({
                waitForFailPoint: "hangBeforeCommitingTxn",
                timesEntered: 1,
                maxTimeMS: 60 * 1000,
            }),
        );
    }

    // Releases the hung commit on 'shard'.
    function releaseHungCommit(shard) {
        assert.commandWorked(
            shard.getDB("admin").runCommand({
                configureFailPoint: "hangBeforeCommitingTxn",
                mode: "off",
            }),
        );
    }

    /**
     * Returns the most recently written 'commitTransaction' oplog entry on 'shard' whose accounting
     * metadata references 'collKey' (a 'db.coll' string). While a transaction's commit is hung on
     * another shard, its commit entry on this shard is already written, so it can be read before the
     * hung commit is released. Its 'ts' is the point the entry was written and its
     * 'o.commitTimestamp' is the transaction's commit floor.
     */
    function latestCapCommitEntry(shard, collKey) {
        let entry = null;
        assert.soon(() => {
            const entries = shard
                .getDB("local")
                .oplog.rs.find({
                    "o.commitTransaction": 1,
                    "o.endOfTransactionScopes": {$exists: true},
                })
                .sort({$natural: -1})
                .limit(20)
                .toArray();
            for (const candidate of entries) {
                const participants =
                    candidate.o.endOfTransactionScopes.collectionParticipants || {};
                if (participants[collKey]) {
                    entry = candidate;
                    return true;
                }
            }
            return false;
        }, "timed out waiting for the commit entry");
        return entry;
    }

    /**
     * Opens a collection-scoped change stream on 'dbA.coll' that requests endOfTransaction events,
     * optionally resuming after the given token.
     */
    function openEndOfTransactionStream(cst, coll, resumeAfter) {
        const changeStreamStage = {showEndOfTransaction: "required"};
        if (resumeAfter) {
            changeStreamStage.resumeAfter = resumeAfter;
        }
        return cst.startWatchingChanges({
            pipeline: [{$changeStream: changeStreamStage}],
            collection: coll,
        });
    }

    /**
     * Runs two coordinated transactions that each straddle the cluster stream's start point, so the
     * stream must perform two backfill rebuilds. One transaction's commit is hung on shard0 and the
     * other's on shard1; each then has one commit entry written before the stream's start point (on
     * the other shard) and one written after it (on the hung shard). 'cap' bounds the number of
     * rebuilds. 'fn' is invoked with the open cluster stream and a 'release' callback that releases
     * the transactions in a deterministic order (higher commit floor first). 'openOpKey', if given,
     * labels the opening aggregate so the rebuilt cursor's operation key can be checked.
     */
    function withTwoStraddlingTransactions(cap, coll, fn, openOpKey) {
        let threadA = null;
        let threadB = null;
        let joinedA = false;
        let joinedB = false;
        try {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {
                    allowEndOfTransaction: true,
                    internalChangeStreamEndOfTransactionMaxRebuilds: cap,
                },
                () => {
                    threadB = startHungShardedTransaction(coll, "B", st.shard0.host);
                    waitForHungCommit(st.shard0);

                    // The two transactions must end up with distinct commit floors: the stream
                    // releases the higher-floor transaction first and relies on the lower-floor
                    // record still requiring a lookback after the first rebuild. Both transactions
                    // are prepared before either commits, so the coordinator can otherwise assign
                    // them the same commit floor (the maximum prepare timestamp), which collapses
                    // the two straddles into one and leaves the stream below the rebuild cap.
                    // Advance the cluster time so A's prepare timestamps are strictly greater than
                    // B's, which was already assigned before B hung.
                    advanceClusterTime(mongos.getDB("admin"));

                    threadA = startHungShardedTransaction(coll, "A", st.shard1.host);
                    waitForHungCommit(st.shard1);

                    // The non-hung commit entry of each transaction is already written (A's on
                    // shard0, B's on shard1). Start the stream just above both of their timestamps,
                    // so those entries are below the stream's start point and only the hung commit
                    // entries (which are written later) are live.
                    const collKey = dbA + "." + coll;
                    const entryA = latestCapCommitEntry(st.shard0, collKey);
                    const entryB = latestCapCommitEntry(st.shard1, collKey);
                    const floorA = entryA.o.commitTimestamp;
                    const floorB = entryB.o.commitTimestamp;
                    assert.neq(
                        timestampCmp(floorA, floorB),
                        0,
                        "the two transactions must have distinct commit floors",
                        {floorA, floorB},
                    );
                    const maxTs = timestampCmp(entryA.ts, entryB.ts) >= 0 ? entryA.ts : entryB.ts;
                    const t0 = Timestamp(maxTs.getTime(), maxTs.getInc() + 1);

                    withChangeStreamTest(mongos.getDB("admin"), (cst) => {
                        const aggregateOptions = {cursor: {batchSize: 1}};
                        if (openOpKey) {
                            aggregateOptions.clientOperationKey = openOpKey;
                        }
                        const cursor = cst.startWatchingAllChangesForCluster(aggregateOptions, {
                            showEndOfTransaction: "whenAvailable",
                            startAtOperationTime: t0,
                        });
                        const getMoreColl = cursor.ns.substring(cursor.ns.indexOf(".") + 1);

                        const release = () => {
                            const higherIsA = timestampCmp(floorA, floorB) >= 0;
                            const higherShard = higherIsA ? st.shard1 : st.shard0;
                            const higherThread = higherIsA ? threadA : threadB;
                            const lowerShard = higherIsA ? st.shard0 : st.shard1;
                            const lowerThread = higherIsA ? threadB : threadA;

                            // Release the higher-floor transaction first, so its record is observed
                            // first and the lower-floor transaction then triggers a second lookback.
                            releaseHungCommit(higherShard);
                            higherThread.join();
                            if (higherIsA) {
                                joinedA = true;
                            } else {
                                joinedB = true;
                            }

                            // The two live records are on different shards, so each takes its
                            // timestamp from its own shard's cluster time. Released back to back,
                            // they can get the same timestamp and the cross-shard merge order is not
                            // deterministic, so waiting forces the second shard's cluster time to
                            // advance and the lower-floor record to be unambiguously ordered after
                            // the higher-floor one.
                            sleep(1200);

                            releaseHungCommit(lowerShard);
                            lowerThread.join();
                            if (higherIsA) {
                                joinedB = true;
                            } else {
                                joinedA = true;
                            }
                        };

                        fn(cst, cursor, getMoreColl, release);
                    });
                },
            );
        } finally {
            // Release any commit still hung, then join the threads that have not been joined yet (a
            // Thread may only be joined once).
            releaseHungCommit(st.shard0);
            releaseHungCommit(st.shard1);
            if (threadA && !joinedA) {
                threadA.join();
            }
            if (threadB && !joinedB) {
                threadB.join();
            }
        }
    }

    before(function () {
        // Periodic noops advance each shard's high water mark, which a whole-cluster change
        // stream (as exercised by the whole-cluster passthrough) needs before it will return
        // events. Without them the streams opened by this test stall.
        st = new ShardingTest({
            shards: 2,
            rs: {nodes: 1, setParameter: {periodicNoopIntervalSecs: 1, writePeriodicNoops: true}},
        });
        st.stopBalancer();
        mongos = st.s;
        shard0Name = st.shard0.shardName;
        shard1Name = st.shard1.shardName;

        assert.commandWorked(mongos.adminCommand({enableSharding: dbA, primaryShard: shard0Name}));
        assert.commandWorked(mongos.adminCommand({enableSharding: dbB, primaryShard: shard1Name}));
        for (const dbName of [dbA, dbB]) {
            for (const coll of [
                collName,
                collNameStartPoint,
                collNamePbrt,
                collNameResume,
                collNameCap,
                collNameStash,
                collNameTwoRebuilds,
                collNameAwaitData,
                collNameOpKey,
            ]) {
                assert.commandWorked(mongos.getDB(dbName).getCollection(coll).insertOne({_id: 0}));
            }
        }
    });

    after(function () {
        st.stop();
    });

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "transparently rebuilds the stream when it opens during a commit span",
        function () {
            // Raise the query log verbosity so the router's backfill-retry log (emitted at Debug(1) by
            // the retry helper) is recorded and can be asserted on below.
            assert.commandWorked(
                mongos.adminCommand({
                    setParameter: 1,
                    logComponentVerbosity: {query: {verbosity: 1}},
                }),
            );

            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    let txnThread = null;
                    withChangeStreamTest(mongos.getDB(dbA), (cst) => {
                        let cursor;
                        try {
                            // Hang the watched shard's prepared commit so the transaction's commit span
                            // straddles the stream's start point: the transaction's commit floor precedes
                            // T0, but the watched shard's commit entry is written only after T0. Releasing
                            // the fail point (when this callback returns) lets the hung commit proceed.
                            withFailPoint(st.shard0, "hangBeforeCommitingTxn", (hangFp) => {
                                txnThread = startCommitSpanTransaction(
                                    mongos.host,
                                    dbA,
                                    dbB,
                                    collName,
                                );

                                // Wait until the watched shard is hanging before its commit. By now the
                                // coordinator has captured the transaction's commit floor.
                                hangFp.wait();

                                // Open the stream at T0 = now, which is after the commit floor.
                                cursor = cst.startWatchingChanges({
                                    pipeline: [
                                        {$changeStream: {showEndOfTransaction: "whenAvailable"}},
                                    ],
                                    collection: collName,
                                });
                            });

                            // The commit entry is not written yet, so the aggregate cannot have rebuilt: its
                            // first batch is empty and the rebuild must happen on the next getMore (the
                            // getMore path; see the note on the aggregate path below).
                            assert.eq(
                                cursor.firstBatch.length,
                                0,
                                "the aggregate must not have rebuilt before the commit entry was written",
                                {firstBatch: cursor.firstBatch},
                            );

                            // The stream must transparently rebuild from the commit floor and emit the
                            // transaction's events followed by the endOfTransaction event.

                            // Join the committing thread before writing the sentinel: releasing the fail
                            // point only lets the hung commit proceed, it does not wait for it to finish, so
                            // the sentinel could otherwise receive an earlier oplog timestamp than the
                            // transaction's commit entry and be delivered first. Bound the stream after the
                            // transaction's events. Clear the cleanup reference so the finally block does not
                            // join the thread a second time.
                            const committingThread = txnThread;
                            txnThread = null;
                            committingThread.join();
                            assert.commandWorked(
                                mongos
                                    .getDB(dbA)
                                    .getCollection(collName)
                                    .insertOne({_id: "sentinel"}),
                            );

                            const changes = cst.getNextChanges(cursor, 3);
                            assert.eq(
                                changes[0].operationType,
                                "insert",
                                "unexpected first event",
                                {
                                    changes,
                                },
                            );
                            assert.eq(changes[0].documentKey._id, 42, "unexpected first insert", {
                                changes,
                            });
                            assert.eq(
                                changes[1].operationType,
                                "endOfTransaction",
                                "expected an endOfTransaction event after the transaction's events",
                                {changes},
                            );
                            assert.eq(
                                changes[2].documentKey._id,
                                "sentinel",
                                "unexpected sentinel event",
                                {
                                    changes,
                                },
                            );

                            // The rebuild happened on this getMore, not on the aggregate: the empty first
                            // batch asserted above proves the aggregate did not rebuild, and the backfilled
                            // insert delivered here proves the getMore did. The getMore path catches the
                            // kickback outside the aggregate retry helper, so it does not emit the retry log
                            // (11637600); see the note on the aggregate path below.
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
        "keeps the opening operation's key on the cursor across a backfill rebuild",
        function () {
            // A client may label its command with a 'clientOperationKey', which the router stamps
            // on the change stream cursor. A transparent end-of-transaction rebuild replaces the
            // cursor in place, and the rebuilt cursor must keep that key instead of adopting the
            // rebuilding getMore's identity: otherwise an internal '_killOperations' targeting the
            // operation that opened the stream no longer finds the cursor.
            const opKeyStr = "57710eee-37cf-4c68-a3ac-0b0b900c15d2";

            withTwoStraddlingTransactions(
                2,
                collNameOpKey,
                (cst, cursor, getMoreColl, release) => {
                    // Pause the getMore right after its rebuild registered the replacement cursor
                    // but before it pins it, so the replacement is idle and reachable only through
                    // the cursor's operation key.
                    const rebuildHangFp = configureFailPoint(
                        mongos,
                        "hangAfterEndOfTransactionBackfillRebuildRegister",
                    );
                    const killThread = new Thread(
                        function (host, opKeyStr) {
                            const conn = new Mongo(host);
                            const admin = conn.getDB("admin");
                            // Wait until the getMore's rebuild has registered the replacement.
                            assert.commandWorked(
                                admin.runCommand({
                                    waitForFailPoint:
                                        "hangAfterEndOfTransactionBackfillRebuildRegister",
                                    timesEntered: 1,
                                    maxTimeMS: 60 * 1000,
                                }),
                            );
                            // The replacement must still carry the opening operation's key, so an
                            // internal killOperations by that key closes it.
                            assert.commandWorked(
                                admin.runCommand({
                                    _killOperations: 1,
                                    operationKeys: [UUID(opKeyStr)],
                                }),
                            );
                            assert.commandWorked(
                                admin.runCommand({
                                    configureFailPoint:
                                        "hangAfterEndOfTransactionBackfillRebuildRegister",
                                    mode: "off",
                                }),
                            );
                        },
                        mongos.host,
                        opKeyStr,
                    );

                    let getMoreRes;
                    try {
                        release();
                        killThread.start();
                        // The getMore that triggers the rebuild pauses inside the rebuild; the
                        // background thread kills the replacement and releases it, and the checkout
                        // then fails because the replacement is gone.
                        assert.soon(
                            () => {
                                getMoreRes = mongos.getDB("admin").runCommand({
                                    getMore: cursor.id,
                                    collection: getMoreColl,
                                    batchSize: 100,
                                });
                                return getMoreRes.ok === 0;
                            },
                            "the getMore triggering the rebuild did not fail",
                            60 * 1000,
                        );
                    } finally {
                        killThread.join();
                        rebuildHangFp.off();
                    }
                    assert.eq(getMoreRes.code, ErrorCodes.CursorNotFound, {getMoreRes});
                },
                UUID(opKeyStr),
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "re-applies the client's await-data timeout to the rebuilt cursor",
        function () {
            // Two transactions straddle the cluster stream's start point, so the stream is
            // transparently rebuilt while it is being read. The replacement cursor is pinned
            // without re-running setUpOperationContextStateForGetMore, so it must re-apply the
            // client's await-data timeout to its merger; otherwise the rest of the fetch waits for
            // a different time than the client asked for. The server asserts the rebuilt cursor's
            // merger carries the timeout when it re-applies it, so a regression fails the stream.
            withTwoStraddlingTransactions(
                2,
                collNameAwaitData,
                (cst, cursor, getMoreColl, release) => {
                    release();

                    let observed = 0;
                    assert.soon(() => {
                        const res = mongos.getDB("admin").runCommand({
                            getMore: cursor.id,
                            collection: getMoreColl,
                            batchSize: 1,
                        });
                        assert(res.ok === 1, "getMore failed during a backfill rebuild", {res});
                        observed += res.cursor.nextBatch.length;
                        return observed >= 2;
                    }, "the rebuilt stream must deliver the backfilled events");
                },
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "does not suppress an event written after a new stream's implicit start point",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    let txnThread = null;
                    let cursor = null;
                    withChangeStreamTest(mongos.getDB(dbA), (cst) => {
                        try {
                            withFailPoint(st.shard0, "hangBeforeCommitingTxn", (hangFp) => {
                                txnThread = startCommitSpanTransaction(
                                    mongos.host,
                                    dbA,
                                    dbB,
                                    collNameStartPoint,
                                );
                                hangFp.wait();

                                // A brand-new stream has no explicit resume option, so its start point is
                                // resolved to "now" implicitly. Open it while the commit is hung and write a
                                // marker immediately afterwards: the marker is after the resolved start
                                // point, so the rebuild that the released commit triggers must not suppress
                                // it.
                                cursor = cst.startWatchingChanges({
                                    pipeline: [
                                        {$changeStream: {showEndOfTransaction: "whenAvailable"}},
                                    ],
                                    collection: collNameStartPoint,
                                });
                                assert.commandWorked(
                                    mongos
                                        .getDB(dbA)
                                        .getCollection(collNameStartPoint)
                                        .insertOne({_id: "marker"}),
                                );

                                // Releasing the fail point lets the hung commit proceed, so the stream
                                // rebuilds from the commit floor on a later getMore.
                            });

                            assert.commandWorked(
                                mongos
                                    .getDB(dbA)
                                    .getCollection(collNameStartPoint)
                                    .insertOne({_id: "sentinel"}),
                            );

                            const changes = collectUntilSentinel(
                                cst,
                                cursor,
                                collNameStartPoint,
                                "sentinel",
                            );
                            assert(
                                changes.some(
                                    (c) =>
                                        c.documentKey &&
                                        bsonWoCompare(c.documentKey._id, "marker") === 0,
                                ),
                                "the stream dropped the marker written after its start point",
                                {changes},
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

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "does not drop an event held back in the stash across a backfill rebuild",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    let txnThread = null;
                    withChangeStreamTest(mongos.getDB(dbA), (cst) => {
                        let cursor;
                        try {
                            // Hang the watched shard's prepared commit so the transaction's commit span
                            // straddles the stream's start point.
                            withFailPoint(st.shard0, "hangBeforeCommitingTxn", (hangFp) => {
                                txnThread = startCommitSpanTransaction(
                                    mongos.host,
                                    dbA,
                                    dbB,
                                    collNameStash,
                                );
                                hangFp.wait();

                                // Open the stream with a batch size of 1, so the second event it reads fills
                                // the batch and the following event is held back in the cursor's stash.
                                cursor = cst.startWatchingChanges({
                                    pipeline: [
                                        {$changeStream: {showEndOfTransaction: "whenAvailable"}},
                                    ],
                                    collection: collNameStash,
                                    aggregateOptions: {cursor: {batchSize: 1}},
                                });
                            });

                            assert.eq(
                                cursor.firstBatch.length,
                                0,
                                "the aggregate must not have rebuilt before the commit entry was written",
                                {firstBatch: cursor.firstBatch},
                            );

                            // Ordinary events written after the stream's start point. With a batch size of
                            // 1, once the batch fills the following event is held back in the cursor's
                            // stash.
                            const coll = mongos.getDB(dbA).getCollection(collNameStash);
                            const insertedIds = ["n1", "n2", "n3"];
                            for (const id of insertedIds) {
                                assert.commandWorked(coll.insertOne({_id: id}));
                            }

                            // Drive getMores one event at a time. Once a couple of events have been handed to
                            // the consumer, release the commit so the next getMore reads the commit entry,
                            // raises the kickback, and rebuilds while later events are still pending.
                            // 'getNextChanges' blocks until it yields an event (failing on its own timeout),
                            // so the loop terminates once every event up to and including the
                            // endOfTransaction event has been observed.
                            const seen = [];
                            let released = false;
                            while (seen.length < insertedIds.length + 1) {
                                const [change] = cst.getNextChanges(cursor, 1);
                                seen.push(change);
                                if (!released && seen.length >= 2) {
                                    releaseHungCommit(st.shard0);
                                    released = true;
                                }
                            }
                            assert(released, "the commit was never released", {seen});

                            // Drain the stream through the sentinel.
                            assert.commandWorked(coll.insertOne({_id: "sentinel"}));
                            const events = seen.concat(
                                collectUntilSentinel(cst, cursor, collNameStash, "sentinel"),
                            );
                            const ids = events.map((e) => e.documentKey && e.documentKey._id);
                            for (const id of insertedIds) {
                                assert(
                                    ids.some((x) => bsonWoCompare(x, id) === 0),
                                    "an event held back in the stash was dropped across the rebuild",
                                    {id, ids},
                                );
                            }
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

    // Note on the aggregate path of the backfill kickback (ClusterAggregate::
    // onEndOfTransactionBackfillError): a fresh change stream cannot exercise it. The router's
    // change-stream v2 aggregate opens its shard cursors with 'batchSize: 0', so their initial
    // batches are always empty; the router's first batch fill schedules the shard getMores but
    // returns EOF before their results arrive. The aggregate's first batch is therefore always
    // empty and the kickback is always caught on the getMore path, which the tests below cover. The
    // aggregate retry remains as defensive handling for a stream that reads a control event while
    // producing its first batch. When it does run, it rewrites the request with the internal
    // backfilling start point and forces the next attempt to reparse the pipeline from that request,
    // so the rebuilt stream scans from the backfill floor rather than repeating the kickback.

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "never regresses the postBatchResumeToken across a backfill rebuild",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    let txnThread = null;
                    withChangeStreamTest(mongos.getDB(dbA), (cst) => {
                        let cursor;
                        try {
                            // Hang the watched shard's prepared commit so the stream opens at T0 = now, after
                            // the commit floor but before the watched shard's commit entry is written.
                            // Releasing the fail point (when this callback returns) lets the hung commit
                            // proceed.
                            withFailPoint(st.shard0, "hangBeforeCommitingTxn", (hangFp) => {
                                txnThread = startCommitSpanTransaction(
                                    mongos.host,
                                    dbA,
                                    dbB,
                                    collNamePbrt,
                                );

                                // Wait until the watched shard is hanging before its commit, then open the
                                // stream at T0 = now, which is after the commit floor.
                                hangFp.wait();

                                cursor = cst.startWatchingChanges({
                                    pipeline: [
                                        {$changeStream: {showEndOfTransaction: "whenAvailable"}},
                                    ],
                                    collection: collNamePbrt,
                                });
                            });

                            // The commit entry is not written yet, so the aggregate cannot have rebuilt: its
                            // first batch is empty and the rebuild happens on a getMore (the getMore path).
                            assert.eq(
                                cursor.firstBatch.length,
                                0,
                                "the aggregate must not have rebuilt before the commit entry was written",
                                {firstBatch: cursor.firstBatch},
                            );

                            // Record the post-batch resume token of every batch, starting with the initial
                            // aggregate response, and the resume token of every delivered event.
                            const pbrts = [];
                            const deliveredTokens = [];
                            const recordPbrt = (cur) => {
                                if (cur.postBatchResumeToken) {
                                    pbrts.push(cur.postBatchResumeToken);
                                }
                                const batch =
                                    cur.nextBatch === undefined ? cur.firstBatch : cur.nextBatch;
                                for (const ev of batch) {
                                    deliveredTokens.push(ev._id);
                                }
                            };
                            recordPbrt(cursor);

                            // The stream must transparently rebuild from the commit floor (an earlier scan
                            // position) and then deliver the transaction's events.
                            assert.commandWorked(
                                mongos
                                    .getDB(dbA)
                                    .getCollection(collNamePbrt)
                                    .insertOne({_id: "sentinel"}),
                            );

                            // Drive one getMore per batch until all three events have been observed,
                            // recording each batch's post-batch resume token. assert.soon bounds the
                            // wait; a getMore that returns no events is retried.
                            let observed = 0;
                            assert.soon(
                                () => {
                                    cursor = cst.getNextBatch(cursor);
                                    recordPbrt(cursor);
                                    const batch =
                                        cursor.nextBatch === undefined
                                            ? cursor.firstBatch
                                            : cursor.nextBatch;
                                    observed += batch.length;
                                    return observed >= 3;
                                },
                                "did not observe all expected events",
                                undefined,
                                undefined,
                                undefined,
                                {pbrts},
                            );

                            // The rebuild keeps the consumer's resume point while re-scanning from the commit
                            // floor, so the post-batch resume token mongos hands back must never sort before a
                            // token it already handed back: the resume position must not go backward in time.
                            assert.gt(
                                pbrts.length,
                                1,
                                "expected multiple batches across the rebuild",
                                {
                                    pbrts,
                                },
                            );
                            for (let i = 1; i < pbrts.length; ++i) {
                                assert.gte(
                                    bsonWoCompare(pbrts[i]._data, pbrts[i - 1]._data),
                                    0,
                                    "postBatchResumeToken regressed below the preceding batch's token",
                                    {previous: pbrts[i - 1], current: pbrts[i]},
                                );
                            }

                            // The rebuild must not replay events the consumer already received: a rebuild
                            // that moved the suppression point backward would re-emit them. Each change
                            // event carries its resume token in its '_id' field, which is unique per event.
                            const seenTokens = new Set();
                            for (const token of deliveredTokens) {
                                const key = tojson(token);
                                assert(
                                    !seenTokens.has(key),
                                    "an event was re-delivered across the rebuild",
                                    {token, deliveredTokens},
                                );
                                seenTokens.add(key);
                            }

                            // The rebuild happened on a getMore, not on the aggregate: the empty first batch
                            // asserted above proves the aggregate did not rebuild. The getMore path catches
                            // the kickback outside the aggregate retry helper, so it does not emit the retry
                            // log (11637600); see the note on the aggregate path above.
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
        "resumes at every event of a multi-transaction sequence",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    withChangeStreamTest(mongos.getDB(dbA), (cst) => {
                        // Open the stream before the transactions so it observes their whole event
                        // sequence.
                        const cursor = openEndOfTransactionStream(cst, collNameResume);

                        // Run several consecutive multi-shard transactions, then bound the sequence with a
                        // non-transactional sentinel insert.
                        const numTransactions = 3;
                        for (let i = 1; i <= numTransactions; ++i) {
                            runShardedTransaction(collNameResume, i);
                        }
                        const sentinelId = "sentinel";
                        assert.commandWorked(
                            mongos
                                .getDB(dbA)
                                .getCollection(collNameResume)
                                .insertOne({_id: sentinelId}),
                        );

                        // Consume the whole sequence up to the sentinel. Each transaction contributes its
                        // insert into the watched collection followed by its endOfTransaction event.
                        const fullSequence = collectUntilSentinel(
                            cst,
                            cursor,
                            collNameResume,
                            sentinelId,
                        );
                        assert.eq(
                            fullSequence.length,
                            2 * numTransactions,
                            "unexpected number of events in the transaction sequence",
                            {fullSequence},
                        );

                        // Resume a fresh stream after each observed transaction event and confirm that it
                        // observes exactly the remaining events, up to the sentinel. This exercises resuming
                        // both after a transaction's insert (which must re-establish the transaction from its
                        // commit metadata) and after its endOfTransaction event.
                        for (let i = 0; i < fullSequence.length - 1; ++i) {
                            const resumeAfter = fullSequence[i];
                            const expected = fullSequence.slice(i + 1);

                            const resumedCursor = openEndOfTransactionStream(
                                cst,
                                collNameResume,
                                resumeAfter._id,
                            );
                            const observed = collectUntilSentinel(
                                cst,
                                resumedCursor,
                                collNameResume,
                                sentinelId,
                            );

                            assert.eq(
                                observed.length,
                                expected.length,
                                "resumed stream observed the wrong number of events",
                                {resumeAfter, expected, observed},
                            );
                            for (let j = 0; j < expected.length; ++j) {
                                // The resumed stream must return the recorded events verbatim, including
                                // the synthesized endOfTransaction events.
                                assertChangeStreamEventEq(observed[j], expected[j]);
                            }
                        }

                        // Resuming after the final transaction event must yield the sentinel as the very
                        // next event.
                        const afterLastCursor = openEndOfTransactionStream(
                            cst,
                            collNameResume,
                            fullSequence[fullSequence.length - 1]._id,
                        );
                        const [afterLast] = cst.getNextChanges(afterLastCursor, 1);
                        assert.eq(
                            afterLast.documentKey._id,
                            sentinelId,
                            "resuming after the final transaction event must yield the sentinel",
                            {afterLast},
                        );
                    });
                },
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "bounds the number of backfill rebuilds by changeStreamEndOfTransactionMaxRebuilds",
        function () {
            // Allow at most one kickback-driven rebuild over the stream's lifetime.
            withTwoStraddlingTransactions(1, collNameCap, (cst, cursor, getMoreColl, release) => {
                release();

                // With the cap at one, the first lookback fits the budget; the second exceeds it and
                // fails the stream with a fatal, non-resumable error that names the cap. Drive
                // getMores until the stream fails. 'assert.soon' propagates an unexpected failure
                // instead of retrying it.
                assert.soon(() => {
                    const res = mongos.getDB("admin").runCommand({
                        getMore: cursor.id,
                        collection: getMoreColl,
                        batchSize: 1,
                    });
                    if (res.ok === 0) {
                        assert.eq(
                            res.code,
                            ErrorCodes.ChangeStreamFatalError,
                            "unexpected getMore failure",
                            {res},
                        );
                        // The failure must name the rebuild cap, proving the stream failed
                        // because it exceeded the budget rather than for another reason.
                        assert(
                            res.errmsg.includes("changeStreamEndOfTransactionMaxRebuilds"),
                            "the failure must name the rebuild cap",
                            {res},
                        );
                        return true;
                    }
                    return false;
                }, "the stream did not fail after exceeding the rebuild cap");
            });
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "honors end-of-transaction rebuild budgets above the view-retry cap",
        function () {
            // The router's view/IFR retry loop is capped at ten attempts, and the end-of-transaction
            // rebuild must not share that cap. With a rebuild budget above ten, exceeding it must
            // still fail the stream with a fatal error rather than leaking the internal backfill
            // kickback. The 'changeStreamEndOfTransactionForceBackfill' fail point raises the
            // kickback on every accounting control event, so a single command rebuilds on every
            // attempt until the budget is exceeded.
            const rebuildBudget = 20;
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {
                    allowEndOfTransaction: true,
                    internalChangeStreamEndOfTransactionMaxRebuilds: rebuildBudget,
                },
                () => {
                    withChangeStreamTest(mongos.getDB("admin"), (cst) => {
                        const cursor = cst.startWatchingAllChangesForCluster(
                            {cursor: {batchSize: 1}},
                            {showEndOfTransaction: "required"},
                        );
                        const getMoreColl = cursor.ns.substring(cursor.ns.indexOf(".") + 1);

                        // The end-of-transaction stage is a router-only stage, so it runs on mongos
                        // and the fail point must be set there.
                        withFailPoint(mongos, "changeStreamEndOfTransactionForceBackfill", () => {
                            runShardedTransaction(collName, "budget");

                            assert.soon(() => {
                                const res = mongos.getDB("admin").runCommand({
                                    getMore: cursor.id,
                                    collection: getMoreColl,
                                    batchSize: 1,
                                });
                                if (res.ok === 0) {
                                    assert.eq(
                                        res.code,
                                        ErrorCodes.ChangeStreamFatalError,
                                        "unexpected getMore failure",
                                        {res},
                                    );
                                    // The failure must name the configured budget, proving the
                                    // rebuilds were not capped at the view-retry limit
                                    // ('kMaxViewRetries' = 10) but ran up to the budget.
                                    assert(
                                        res.errmsg.includes(
                                            "changeStreamEndOfTransactionMaxRebuilds' = " +
                                                rebuildBudget,
                                        ),
                                        "the failure must name the configured rebuild " + "budget",
                                        {res, rebuildBudget},
                                    );
                                    return true;
                                }
                                return false;
                            }, "the stream did not fail after exceeding the rebuild " + "budget");
                        });
                    });
                },
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "rebuilds again on a second backfill kickback using the original aggregate command",
        function () {
            // Allow two rebuilds, so the second one actually runs. The second rebuild runs inside
            // the getMore, whose op description is the getMore document, so it must reuse the
            // original aggregate command rather than reparsing the getMore as an aggregate.
            withTwoStraddlingTransactions(
                2,
                collNameTwoRebuilds,
                (cst, cursor, getMoreColl, release) => {
                    release();

                    // Both rebuilds must succeed, so the stream delivers the transactions' events
                    // instead of failing with a parse error. Drive the getMores through the fixture
                    // so its resume-token checks ('updateResumeToken') run across the rebuilds;
                    // assert.soon bounds the wait and a getMore that returns no events is retried.
                    // Record each delivered event's resume token, so the rebuilds can be checked for
                    // re-delivery.
                    const deliveredTokens = [];
                    const recordBatch = (cur) => {
                        const batch = cur.nextBatch === undefined ? cur.firstBatch : cur.nextBatch;
                        for (const ev of batch) {
                            deliveredTokens.push(ev._id);
                        }
                    };
                    recordBatch(cursor);

                    let observed = 0;
                    assert.soon(
                        () => {
                            cursor = cst.getNextBatch(cursor);
                            recordBatch(cursor);
                            observed += cursor.nextBatch.length;
                            return observed >= 2;
                        },
                        () => "the stream did not deliver the backfilled events",
                        undefined,
                        undefined,
                        undefined,
                        {observed},
                    );

                    // The two rebuilds keep the consumer's resume position while re-scanning from the
                    // commit floors, so an event the consumer already received must not be delivered
                    // again. The fixture's monotonicity check covers a regressed resume position; this
                    // covers a re-delivered event whose resume token is unchanged, which that check
                    // permits. Each event carries its resume token in its '_id' field.
                    const seenTokens = new Set();
                    for (const token of deliveredTokens) {
                        const key = tojson(token);
                        assert(
                            !seenTokens.has(key),
                            "an event was re-delivered across the rebuilds",
                            {token, deliveredTokens},
                        );
                        seenTokens.add(key);
                    }
                },
            );
        },
    );
});
