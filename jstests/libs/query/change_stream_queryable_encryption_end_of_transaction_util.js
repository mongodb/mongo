/**
 * Helpers for tests that check how Queryable Encryption writes appear in change streams that
 * request 'endOfTransaction' events.
 *
 * Every encrypted write (insert, update, delete, findAndModify) runs inside an internal transaction that
 * touches the encrypted collection and its ESC and ECOC state collections. A change stream that
 * asks for endOfTransaction events must therefore close each of these internal transactions with
 * exactly one event.
 */
import {EncryptedClient} from "jstests/fle2/libs/encrypted_client_util.js";
import {assertEndOfTransaction, collectUntil} from "jstests/libs/query/change_stream_util.js";

/**
 * Creates an encrypted collection with one equality-encrypted field ('first'). Must be called before any
 * change stream is opened, so that the stream does not see the collection's creation.
 */
export function createEncryptedCollection(conn, dbName, collName) {
    const client = new EncryptedClient(conn, dbName);
    assert.commandWorked(
        client.createEncryptionCollection(collName, {
            encryptedFields: {
                fields: [
                    {
                        path: "first",
                        bsonType: "string",
                        queries: {queryType: "equality", contention: 0},
                    },
                ],
            },
        }),
    );
    const names = client.getStateCollectionNamespaces(collName);
    return {
        client,
        dbName,
        ecoll: client.getDB()[collName],
        edcName: collName,
        escName: names.esc,
        ecocName: names.ecoc,
    };
}

/**
 * Opens a collection-scoped stream on the encrypted collection and a whole-database stream, both
 * requiring endOfTransaction events. Returns the two cursors.
 */
export function openStreams(cst, db, collName) {
    const spec = {
        showEndOfTransaction: "required",
        showExpandedEvents: true,
        showCommitTimestamp: true,
    };
    return {
        collStream: cst.startWatchingChanges({
            pipeline: [{$changeStream: spec}],
            collection: db[collName],
            doNotModifyInPassthroughs: true,
        }),
        dbStream: cst.startWatchingChanges({
            pipeline: [{$changeStream: spec}],
            collection: 1,
            doNotModifyInPassthroughs: true,
        }),
    };
}

const kSentinelPrefix = "sentinel_";

/**
 * Creates a sentinel event named 'label' and returns the sentinel's index name. The sentinel is an
 * index build on the encrypted collection: a non-transactional event that both the collection
 * stream and the database stream observe, so it bounds a drain without producing transactional
 * events of its own.
 *
 * 'label' must be unique within the test: building an index that already exists is a no-op and
 * produces no event, so a reused label would make the drain wait for an event that never comes.
 */
function createSentinel(db, collName, label) {
    const name = kSentinelPrefix + label;
    assert(
        !db[collName].getIndexes().some((index) => index.name === name),
        `sentinel '${label}' was already used; sentinel labels must be unique`,
    );
    assert.commandWorked(db[collName].createIndex({[name]: 1}, {name}));
    return name;
}

/**
 * Returns true if 'event' is the createIndexes event of a sentinel created by 'createSentinel'.
 */
function isSentinelEvent(event) {
    return (
        event.operationType === "createIndexes" &&
        event.operationDescription.indexes.every((index) => index.name.startsWith(kSentinelPrefix))
    );
}

/**
 * Reads 'cursor' until 'sentinel' is seen and returns all events before it. Sentinels from earlier
 * drains are dropped: on a sharded collection every shard that owns a chunk reports the index
 * build, so a sentinel can be seen more than once and the later copies arrive during a later drain.
 */
function drainUntilSentinel(cst, cursor, sentinel) {
    const events = collectUntil(
        cst,
        cursor,
        (event) =>
            event.operationType === "createIndexes" &&
            event.operationDescription.indexes.some((index) => index.name === sentinel),
        {includeMatch: false, msg: `did not observe sentinel '${sentinel}'`},
    );
    return events.filter((event) => !isSentinelEvent(event));
}

function txnIdOf(event) {
    return tojsononeline({lsid: event.lsid, txnNumber: event.txnNumber});
}

/**
 * Groups 'events' by the transaction that produced them and checks the invariants every stream
 * must satisfy:
 *  - no event follows its transaction's endOfTransaction event,
 *  - every transaction that produced a data event is closed by exactly one endOfTransaction event,
 *  - every endOfTransaction event closes a transaction that produced a data event.
 *
 * Returns a map from transaction id to {data: [...], eot: event}.
 */
function groupAndCheckTransactions(events) {
    assertEndOfTransaction(events);

    const txns = new Map();
    for (const event of events) {
        assert(
            event.hasOwnProperty("lsid") && event.hasOwnProperty("txnNumber"),
            "Every encrypted write must be transactional, got: " + tojson(event),
        );
        const id = txnIdOf(event);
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

function namespaceOf(event) {
    return `${event.ns.db}.${event.ns.coll}`;
}

/**
 * Runs 'writeFn', then drains both streams up to the sentinel 'sentinelLabel' (see
 * 'createSentinel') and returns {collTxns, dbTxns}, the grouped and checked transactions of each
 * stream.
 */
export function runWriteAndDrain(cst, db, collName, streams, sentinelLabel, writeFn) {
    writeFn();
    const sentinel = createSentinel(db, collName, sentinelLabel);
    const collEvents = drainUntilSentinel(cst, streams.collStream, sentinel);
    const dbEvents = drainUntilSentinel(cst, streams.dbStream, sentinel);
    return {
        collTxns: groupAndCheckTransactions(collEvents),
        dbTxns: groupAndCheckTransactions(dbEvents),
    };
}

/**
 * Checks that an encrypted write that produced an 'edcOpType' event on the encrypted collection did
 * so in a single transaction together with its ESC and ECOC writes, as seen by the whole-database
 * stream, and that the collection stream saw the same transaction, also closed. A delete writes no
 * state collections, so pass 'writesStateCollections: false' for it. Returns the whole-database
 * stream's {data, eot} for that transaction.
 */
export function assertWriteIsOneClosedTransaction(
    encrypted,
    result,
    edcOpType,
    {writesStateCollections = true} = {},
) {
    const dbEdcTxns = [...result.dbTxns].filter(([_, txn]) =>
        txn.data.some(
            (e) =>
                e.operationType === edcOpType &&
                namespaceOf(e) === `${encrypted.dbName}.${encrypted.edcName}`,
        ),
    );
    assert.eq(1, dbEdcTxns.length, `expected one transaction with an EDC ${edcOpType}`, {
        dbTxns: [...result.dbTxns],
    });
    const [id, dbTxn] = dbEdcTxns[0];

    const namespaces = new Set(dbTxn.data.map(namespaceOf));
    const expectedColls = writesStateCollections
        ? [encrypted.edcName, encrypted.escName, encrypted.ecocName]
        : [encrypted.edcName];
    for (const coll of expectedColls) {
        assert(
            namespaces.has(`${encrypted.dbName}.${coll}`),
            `the internal transaction did not write ${coll}`,
            {data: dbTxn.data},
        );
    }

    const collTxn = result.collTxns.get(id);
    assert(collTxn, "the collection stream did not see transaction " + id, {
        collTxns: [...result.collTxns],
    });
    assert(
        collTxn.data.every((e) => namespaceOf(e) === `${encrypted.dbName}.${encrypted.edcName}`),
        "the collection stream must only see the encrypted collection",
        {data: collTxn.data},
    );
    return dbTxn;
}
