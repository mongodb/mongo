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
import {
    assertNoEventsAfterEndOfTransaction,
    collectUntilSentinel,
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
