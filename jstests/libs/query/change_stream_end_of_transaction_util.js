/**
 * Helpers for tests that check which change events a multi-document transaction produces when the
 * change stream requires 'endOfTransaction' events.
 *
 * A test runs a transaction, writes a sentinel event, and drains a collection stream and a
 * whole-database stream up to that sentinel. The events of the transaction are then selected by
 * their {lsid, txnNumber} and compared with the expected operations, followed by exactly one
 * endOfTransaction event.
 *
 * Events are selected by transaction id rather than assumed to be transactional because plain
 * writes made with retryable writes also carry an lsid and a txnNumber.
 */
import {withTxnAndAutoRetryOnMongos} from "jstests/libs/auto_retry_transaction_in_sharding.js";
import {waitForCurOpByFailPointNoNS} from "jstests/libs/curop_helpers.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {
    advanceClusterTime,
    assertNoEventsAfterEndOfTransaction,
    collectUntilSentinel,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";

/**
 * Opens a collection-scoped stream on 'collName' and a whole-database stream, both requiring
 * endOfTransaction events, and returns the two cursors.
 *
 * By default the 'lsid.uid' field is projected away, as it cannot be derived from the session;
 * pass 'stripLsidUid: false' to see the events unmodified. Pass 'showCommitTimestamp: true' to
 * request the 'commitTimestamp' field.
 */
export function openEndOfTransactionStreams(
    cst,
    db,
    collName,
    {showCommitTimestamp = false, stripLsidUid = true} = {},
) {
    const spec = {showEndOfTransaction: "required", showExpandedEvents: true};
    if (showCommitTimestamp) {
        spec.showCommitTimestamp = true;
    }
    const pipeline = [{$changeStream: spec}];
    if (stripLsidUid) {
        pipeline.push({$project: {"lsid.uid": 0, "operationDescription.lsid.uid": 0}});
    }
    return {
        collStream: cst.startWatchingChanges({
            pipeline,
            collection: db[collName],
            doNotModifyInPassthroughs: true,
        }),
        dbStream: cst.startWatchingChanges({
            pipeline,
            collection: 1,
            doNotModifyInPassthroughs: true,
        }),
    };
}

// Serializes a transaction number, which is a NumberLong in change events and may be a plain number
// when it comes from a session, without going through a lossy JavaScript Number.
function txnNumberString(txnNumber) {
    return (txnNumber instanceof NumberLong ? txnNumber : NumberLong(txnNumber)).toString();
}

/**
 * Returns a string identifying the transaction 'txnNumber' of the session with id 'lsid'.
 * 'lsid' is either a session id or the 'lsid' field of a change event; its 'uid' is ignored.
 *
 * The internal sessions that the server uses for retryable writes all share the 'id' of their
 * parent session and the same top-level 'txnNumber', and are told apart by the 'txnNumber' and
 * 'txnUUID' of their 'lsid'. Those fields are therefore part of the key.
 */
export function txnKey(lsid, txnNumber) {
    const internalTxnNumber = lsid.hasOwnProperty("txnNumber")
        ? txnNumberString(lsid.txnNumber)
        : "";
    const internalTxnUUID = lsid.hasOwnProperty("txnUUID") ? tojson(lsid.txnUUID) : "";
    return [tojson(lsid.id), internalTxnNumber, internalTxnUUID, txnNumberString(txnNumber)].join(
        "|",
    );
}

/** Returns the 'db.coll' namespace of a change event. */
export function namespaceOf(event) {
    return `${event.ns.db}.${event.ns.coll}`;
}

/**
 * Groups 'events' by the transaction that produced them and checks the invariants every stream
 * must satisfy:
 *  - no event follows its transaction's endOfTransaction event,
 *  - every transaction that produced a data event is closed by exactly one endOfTransaction event,
 *  - every endOfTransaction event closes a transaction that produced a data event.
 *
 * Every event in 'events' must be transactional. Returns a map from transaction id to
 * {data: [...], eot: event}.
 */
export function groupAndCheckTransactions(events) {
    assertNoEventsAfterEndOfTransaction(events);

    const txns = new Map();
    for (const event of events) {
        assert(
            event.hasOwnProperty("lsid") && event.hasOwnProperty("txnNumber"),
            "Every event must be transactional, got: " + tojson(event),
        );
        const id = txnKey(event.lsid, event.txnNumber);
        if (!txns.has(id)) {
            txns.set(id, {data: [], eot: undefined});
        }
        const txn = txns.get(id);
        if (event.operationType === "endOfTransaction") {
            assert.eq(undefined, txn.eot, "More than one endOfTransaction event for " + id, {
                events,
            });
            txn.eot = event;
        } else {
            txn.data.push(event);
        }
    }

    for (const [id, txn] of txns) {
        assert.gt(txn.data.length, 0, "endOfTransaction event without data events for " + id, {
            events,
        });
        assert(txn.eot, "Transaction " + id + " was never closed by endOfTransaction", {events});
    }
    return txns;
}

function eventTxnKey(event) {
    return event.hasOwnProperty("lsid") ? txnKey(event.lsid, event.txnNumber) : undefined;
}

/**
 * Runs 'txnFn' in a transaction on 'session' and returns the change events of that transaction
 * as {collEvents, dbEvents, lsid, txnNumber}.
 *
 * 'setup', if given, runs before the transaction, for example to insert the documents the
 * transaction operates on. Its events are discarded.
 *
 * 'label' must be unique within the test: it names the sentinel document that bounds the drain.
 */
export function runTxnAndDrain({
    cst,
    db,
    collName,
    streams,
    session,
    label,
    txnFn,
    setup = () => {},
    txnOptions = {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}},
}) {
    setup();
    withTxnAndAutoRetryOnMongos(session, txnFn, txnOptions);
    // 'txnFn' can be retried by 'withTxnAndAutoRetryOnMongos'; the transaction that committed is
    // the one the session is left on.
    const lsid = session.getSessionId();
    const txnNumber = session.getTxnNumber_forTesting();

    const sentinelId = {sentinel: label};
    assert.commandWorked(db[collName].insert({_id: sentinelId}, {writeConcern: {w: "majority"}}));
    const drain = (cursor) => {
        const events = collectUntilSentinel(cst, cursor, collName, sentinelId);
        assertNoEventsAfterEndOfTransaction(events);
        return events.filter((event) => eventTxnKey(event) === txnKey(lsid, txnNumber));
    };
    return {
        collEvents: drain(streams.collStream),
        dbEvents: drain(streams.dbStream),
        lsid,
        txnNumber,
    };
}

/**
 * Runs 'txnFn' in a transaction on 'session' that is expected not to commit, and asserts that it
 * produced no change event at all on either stream, in particular no endOfTransaction event.
 *
 * 'txnFn' must itself assert how the transaction fails: either a statement fails (for example with
 * 'assert.commandFailedWithCode'), or the commit does ('session.commitTransaction_forTesting()'
 * returns the failure instead of throwing). Whatever state the transaction is left in is aborted
 * afterwards. 'setup', if given, runs before the transaction.
 *
 * 'label' must be unique within the test: it names the sentinel document that bounds the drain.
 * The default 'txnOptions' use local read concern because 'create' does not support snapshot.
 */
export function runAbortedTxnAndAssertNoEvents({
    cst,
    db,
    collName,
    streams,
    session,
    label,
    txnFn,
    setup = () => {},
    txnOptions = {readConcern: {level: "local"}, writeConcern: {w: "majority"}},
}) {
    setup();
    session.startTransaction(txnOptions);
    try {
        txnFn();
    } finally {
        try {
            session.abortTransaction();
        } catch (e) {
            // The transaction was already aborted by the failure.
        }
    }
    const lsid = session.getSessionId();
    const txnNumber = session.getTxnNumber_forTesting();

    const sentinelId = {sentinel: label};
    assert.commandWorked(db[collName].insert({_id: sentinelId}, {writeConcern: {w: "majority"}}));
    for (const [name, cursor] of Object.entries(streams)) {
        const events = collectUntilSentinel(cst, cursor, collName, sentinelId);
        const txnEvents = events.filter((event) => eventTxnKey(event) === txnKey(lsid, txnNumber));
        assert.eq(0, txnEvents.length, `the aborted transaction produced events on ${name}`, {
            txnEvents,
        });
    }
}

/**
 * Asserts that 'events', the events of one transaction as returned by 'runTxnAndDrain', consist of
 * the operations in 'expectedOps' in order, followed by exactly one endOfTransaction event.
 * 'expectedOps' is an array of {operationType, coll, db?, id?}, where 'db' defaults to 'dbName'.
 * Every event must carry the lsid and txnNumber of the transaction, and so must the
 * endOfTransaction event, in its operationDescription as well.
 *
 * With 'ordered: false' the data events may arrive in any order, as they do when the transaction
 * writes on several shards, and each expected operation must also give the '_id' of the document
 * it affects as 'id'.
 */
export function assertTxnEvents(
    events,
    {lsid, txnNumber},
    expectedOps,
    dbName,
    {ordered = true} = {},
) {
    const msg = {events, expectedOps};
    assert.eq(expectedOps.length + 1, events.length, "unexpected number of events", msg);

    const dataEvents = events.slice(0, -1);
    if (ordered) {
        expectedOps.forEach((expected, i) => {
            const event = dataEvents[i];
            assert.eq(expected.operationType, event.operationType, `event ${i}`, msg);
            assert.eq(expected.coll, event.ns.coll, `event ${i}`, msg);
            assert.eq(expected.db ?? dbName, event.ns.db, `event ${i}`, msg);
        });
    } else {
        const describeOp = (operationType, db, coll, id) =>
            `${operationType} ${db}.${coll} ${tojson(id)}`;
        const actual = dataEvents.map((e) =>
            describeOp(e.operationType, e.ns.db, e.ns.coll, e.documentKey._id),
        );
        const expected = expectedOps.map((e) => {
            assert(e.hasOwnProperty("id"), "unordered expectations need an 'id'", {e});
            return describeOp(e.operationType, e.db ?? dbName, e.coll, e.id);
        });
        assert.eq(expected.sort(), actual.sort(), "unexpected events", msg);
    }

    const eot = events[events.length - 1];
    assert.eq("endOfTransaction", eot.operationType, "transaction was not closed", msg);
    assert.eq(
        txnKey(lsid, txnNumber),
        txnKey(eot.operationDescription.lsid, eot.operationDescription.txnNumber),
        "endOfTransaction operationDescription does not identify the transaction",
        msg,
    );
}

/**
 * Starts a background thread that runs a coordinated multi-shard transaction writing one document
 * with '_id: id' into 'coll' on each of 'dbA' and 'dbB' (one per shard), and hangs its commit on
 * 'shardToHangHost' until the 'hangBeforeCommitingTxn' fail point is turned off. The thread targets
 * the fail point at its own session, so exactly its transaction hangs. Returns the started thread;
 * join it to wait for the commit to complete.
 */
export function startHungShardedTransaction({mongos, dbA, dbB, coll, id, shardToHangHost}) {
    const txnThread = new Thread(
        function (mongosHost, dbA, dbB, coll, shardHost, id, withSession) {
            const conn = new Mongo(mongosHost);
            withSession(
                conn,
                (session) => {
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
                },
                {causalConsistency: false},
            );
        },
        mongos.host,
        dbA,
        dbB,
        coll,
        shardToHangHost,
        id,
        withSession,
    );
    txnThread.start();
    return txnThread;
}

// Waits until the target transaction is actually blocked in the fail point. Its hit count is
// process-wide and cumulative, so 'waitForFailPoint' with a fixed 'timesEntered' returns
// immediately once an earlier test case has hit it.
export function waitForHungCommit(shard) {
    waitForCurOpByFailPointNoNS(shard.getDB("admin"), "hangBeforeCommitingTxn", {
        "command.commitTransaction": {$exists: true},
    });
}

// Releases the hung commit on 'shard'.
export function releaseHungCommit(shard) {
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
 * hung commit is released. Its 'ts' is the point the entry was written and its 'o.commitTimestamp'
 * is the transaction's commit floor.
 */
export function latestCapCommitEntry(shard, collKey) {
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
            const participants = candidate.o.endOfTransactionScopes.collectionParticipants || {};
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
 * Runs two coordinated transactions that each straddle the cluster stream's start point, so the
 * stream must perform backfill rebuilds. One transaction's commit is hung on shard0 and the other's
 * on shard1; each then has one commit entry written before the stream's start point (on the other
 * shard) and one written after it (on the hung shard). 'cap' bounds the number of rebuilds. 'fn' is
 * invoked with the open cluster stream, the getMore collection, and a 'release' callback that
 * releases the transactions in a deterministic order (higher commit floor first).
 *
 * 'openOpKey', if given, labels the opening aggregate so the rebuilt cursor's operation key can be
 * checked. 'showEndOfTransaction' selects the stream's end-of-transaction mode and defaults to
 * 'whenAvailable'. 'querySettings', if given, is attached to the opening aggregate and survives
 * rebuilds, so knobs can be overridden for the stream.
 */
export function withTwoStraddlingTransactions(
    cap,
    coll,
    fn,
    {mongos, st, dbA, dbB, openOpKey, showEndOfTransaction = "whenAvailable", querySettings},
) {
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
                threadB = startHungShardedTransaction({
                    mongos,
                    dbA,
                    dbB,
                    coll,
                    id: "B",
                    shardToHangHost: st.shard0.host,
                });
                waitForHungCommit(st.shard0);

                // The two transactions must end up with distinct commit floors: the stream releases
                // the higher-floor transaction first and relies on the lower-floor record still
                // requiring a lookback after the first rebuild. Both transactions are prepared
                // before either commits, so the coordinator can otherwise assign them the same
                // commit floor (the maximum prepare timestamp), which collapses the two straddles
                // into one and leaves the stream below the rebuild cap. Advance the cluster time so
                // A's prepare timestamps are strictly greater than B's, which was already assigned
                // before B hung.
                advanceClusterTime(mongos.getDB("admin"));

                threadA = startHungShardedTransaction({
                    mongos,
                    dbA,
                    dbB,
                    coll,
                    id: "A",
                    shardToHangHost: st.shard1.host,
                });
                waitForHungCommit(st.shard1);

                // The non-hung commit entry of each transaction is already written (A's on shard0,
                // B's on shard1). Start the stream just above both of their timestamps, so those
                // entries are below the stream's start point and only the hung commit entries (which
                // are written later) are live.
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
                    const cursor = cst.startWatchingAllChangesForCluster(
                        aggregateOptions,
                        {
                            showEndOfTransaction,
                            startAtOperationTime: t0,
                        },
                        querySettings,
                    );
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

                        // The two live records are on different shards, so each takes its timestamp
                        // from its own shard's cluster time. Released back to back, they can get the
                        // same timestamp and the cross-shard merge order is not deterministic, so
                        // waiting forces the second shard's cluster time to advance and the
                        // lower-floor record to be unambiguously ordered after the higher-floor one.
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
