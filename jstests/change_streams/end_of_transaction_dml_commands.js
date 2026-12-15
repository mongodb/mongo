/**
 * Tests that every DML command that can modify data inside a transaction (insert, update, replace,
 * delete, findAndModify and bulkWrite) produces change events carrying the transaction's lsid and
 * txnNumber, followed by exactly one endOfTransaction event, on both a collection stream and a
 * whole-database stream.
 *
 * @tags: [
 *   uses_transactions,
 *   uses_change_streams,
 *   uses_end_of_transaction_events,
 *   assumes_unsharded_collection,
 *   assumes_stable_shard_list,
 *   assumes_read_preference_unchanged,
 *   requires_majority_read_concern,
 *   requires_snapshot_read,
 *   requires_fcv_90,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ChangeStreamTest, isEndOfTransactionUsable} from "jstests/libs/query/change_stream_util.js";
import {setParametersOnAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {
    assertTxnEvents,
    openEndOfTransactionStreams,
    runAbortedTxnAndAssertNoEvents,
    runTxnAndDrain,
} from "jstests/libs/query/change_stream_end_of_transaction_util.js";

if (!isEndOfTransactionUsable(db)) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("change events of DML commands inside a transaction", function () {
    const collName = jsTestName() + "_coll";
    const otherCollName = jsTestName() + "_other";

    let testDb;
    let coll;
    let otherColl;
    let session;
    let sessionDb;
    let sessionColl;
    let sessionOtherColl;
    let cst;
    let streams;

    let prevAllowEndOfTransaction;

    before(function () {
        // The write path only records the end-of-transaction accounting metadata in the oplog when
        // 'allowEndOfTransaction' is set, and that metadata is what the endOfTransaction events are
        // synthesized from. Enable it explicitly rather than relying on the default.
        prevAllowEndOfTransaction = assert.commandWorked(
            db.adminCommand({getParameter: 1, allowEndOfTransaction: 1}),
        ).allowEndOfTransaction;
        setParametersOnAllNonConfigNodes(db.getMongo(), {allowEndOfTransaction: true});

        testDb = db.getSiblingDB(jsTestName() + "_db");
        assert.commandWorked(testDb.dropDatabase());
        coll = testDb[collName];
        otherColl = testDb[otherCollName];
        assert.commandWorked(testDb.createCollection(collName));
        assert.commandWorked(testDb.createCollection(otherCollName));

        // Create the session handles before the transactions start: in sharded fixtures, touching
        // db[collName] can implicitly shard the collection, which is not allowed in a transaction.
        session = testDb.getMongo().startSession({causalConsistency: false});
        sessionDb = session.getDatabase(testDb.getName());
        sessionColl = sessionDb[collName];
        sessionOtherColl = sessionDb[otherCollName];

        cst = new ChangeStreamTest(testDb);
        streams = openEndOfTransactionStreams(cst, testDb, collName);
    });

    after(function () {
        cst.cleanUp();
        session.endSession();
        setParametersOnAllNonConfigNodes(db.getMongo(), {
            allowEndOfTransaction: prevAllowEndOfTransaction,
        });
    });

    /**
     * Runs 'txnFn' in a transaction and asserts that the transaction produced 'expectedOps' (each
     * {operationType, coll}) followed by one endOfTransaction event. The whole-database stream
     * sees all of 'expectedOps'; the collection stream sees only those on the watched collection.
     */
    function runTxnAndAssertEvents(label, {setup, txnFn, expectedOps}) {
        const result = runTxnAndDrain({
            cst,
            db: testDb,
            collName,
            streams,
            session,
            label,
            setup,
            txnFn,
        });
        assertTxnEvents(result.dbEvents, result, expectedOps, testDb.getName());
        assertTxnEvents(
            result.collEvents,
            result,
            expectedOps.filter((op) => op.coll === collName),
            testDb.getName(),
        );
    }

    const op = (operationType, coll = collName) => ({operationType, coll});

    it("closes the transaction of an insert", function () {
        runTxnAndAssertEvents("insert", {
            txnFn: () => assert.commandWorked(sessionColl.insert({_id: 1, a: 0})),
            expectedOps: [op("insert")],
        });
    });

    it("closes the transaction of an insertMany", function () {
        runTxnAndAssertEvents("insertMany", {
            txnFn: () =>
                assert.commandWorked(sessionColl.insertMany([{_id: 2}, {_id: 3}, {_id: 4}])),
            expectedOps: [op("insert"), op("insert"), op("insert")],
        });
    });

    it("closes the transaction of an update", function () {
        runTxnAndAssertEvents("update", {
            setup: () => assert.commandWorked(coll.insert({_id: 10, a: 0})),
            txnFn: () => assert.commandWorked(sessionColl.updateOne({_id: 10}, {$set: {a: 1}})),
            expectedOps: [op("update")],
        });
    });

    it("closes the transaction of an updateMany", function () {
        runTxnAndAssertEvents("updateMany", {
            setup: () =>
                assert.commandWorked(
                    coll.insertMany([
                        {_id: 11, g: 1},
                        {_id: 12, g: 1},
                    ]),
                ),
            txnFn: () => assert.commandWorked(sessionColl.updateMany({g: 1}, {$set: {a: 1}})),
            expectedOps: [op("update"), op("update")],
        });
    });

    it("closes the transaction of a replace", function () {
        runTxnAndAssertEvents("replace", {
            setup: () => assert.commandWorked(coll.insert({_id: 20, a: 0})),
            txnFn: () => assert.commandWorked(sessionColl.replaceOne({_id: 20}, {_id: 20, b: 1})),
            expectedOps: [op("replace")],
        });
    });

    it("closes the transaction of an upsert", function () {
        runTxnAndAssertEvents("upsert", {
            txnFn: () =>
                assert.commandWorked(
                    sessionColl.updateOne({_id: 30}, {$set: {a: 1}}, {upsert: true}),
                ),
            expectedOps: [op("insert")],
        });
    });

    it("closes the transaction of an upsert that updates an existing document", function () {
        runTxnAndAssertEvents("upsertExisting", {
            setup: () => assert.commandWorked(coll.insert({_id: 31, a: 0})),
            txnFn: () =>
                assert.commandWorked(
                    sessionColl.updateOne({_id: 31}, {$set: {a: 1}}, {upsert: true}),
                ),
            expectedOps: [op("update")],
        });
    });

    it("closes the transaction of a delete", function () {
        runTxnAndAssertEvents("delete", {
            setup: () => assert.commandWorked(coll.insert({_id: 40})),
            txnFn: () => assert.commandWorked(sessionColl.deleteOne({_id: 40})),
            expectedOps: [op("delete")],
        });
    });

    it("closes the transaction of a deleteMany", function () {
        runTxnAndAssertEvents("deleteMany", {
            setup: () =>
                assert.commandWorked(
                    coll.insertMany([
                        {_id: 41, g: 2},
                        {_id: 42, g: 2},
                    ]),
                ),
            txnFn: () => assert.commandWorked(sessionColl.deleteMany({g: 2})),
            expectedOps: [op("delete"), op("delete")],
        });
    });

    it("closes the transaction of a findAndModify update", function () {
        runTxnAndAssertEvents("findAndModifyUpdate", {
            setup: () => assert.commandWorked(coll.insert({_id: 50, a: 0})),
            txnFn: () =>
                assert.commandWorked(
                    sessionDb.runCommand({
                        findAndModify: collName,
                        query: {_id: 50},
                        update: {$set: {a: 1}},
                    }),
                ),
            expectedOps: [op("update")],
        });
    });

    it("closes the transaction of a findAndModify replacement", function () {
        runTxnAndAssertEvents("findAndModifyReplace", {
            setup: () => assert.commandWorked(coll.insert({_id: 51, a: 0})),
            txnFn: () =>
                assert.commandWorked(
                    sessionDb.runCommand({
                        findAndModify: collName,
                        query: {_id: 51},
                        update: {_id: 51, b: 1},
                    }),
                ),
            expectedOps: [op("replace")],
        });
    });

    it("closes the transaction of a findAndModify remove", function () {
        runTxnAndAssertEvents("findAndModifyRemove", {
            setup: () => assert.commandWorked(coll.insert({_id: 52})),
            txnFn: () =>
                assert.commandWorked(
                    sessionDb.runCommand({
                        findAndModify: collName,
                        query: {_id: 52},
                        remove: true,
                    }),
                ),
            expectedOps: [op("delete")],
        });
    });

    it("closes the transaction of a findAndModify upsert", function () {
        runTxnAndAssertEvents("findAndModifyUpsert", {
            txnFn: () =>
                assert.commandWorked(
                    sessionDb.runCommand({
                        findAndModify: collName,
                        query: {_id: 53},
                        update: {$set: {a: 1}},
                        upsert: true,
                    }),
                ),
            expectedOps: [op("insert")],
        });
    });

    it("closes the transaction of a findAndModify upsert that updates an existing document", function () {
        runTxnAndAssertEvents("findAndModifyUpsertExisting", {
            setup: () => assert.commandWorked(coll.insert({_id: 54, a: 0})),
            txnFn: () =>
                assert.commandWorked(
                    sessionDb.runCommand({
                        findAndModify: collName,
                        query: {_id: 54},
                        update: {$set: {a: 1}},
                        upsert: true,
                    }),
                ),
            expectedOps: [op("update")],
        });
    });

    it("closes the transaction of a bulkWrite across two collections", function () {
        const ns = (c) => ({ns: `${testDb.getName()}.${c}`});
        runTxnAndAssertEvents("bulkWrite", {
            setup: () => {
                assert.commandWorked(
                    coll.insertMany([{_id: 60, a: 0}, {_id: 61}, {_id: 62, a: 0}]),
                );
                assert.commandWorked(otherColl.insert({_id: 63}));
            },
            txnFn: () => {
                const res = assert.commandWorked(
                    session.getDatabase("admin").runCommand({
                        bulkWrite: 1,
                        ops: [
                            {insert: 0, document: {_id: 64}},
                            {update: 0, filter: {_id: 60}, updateMods: {$set: {a: 1}}},
                            {update: 0, filter: {_id: 62}, updateMods: {_id: 62, b: 1}},
                            {delete: 0, filter: {_id: 61}},
                            {insert: 1, document: {_id: 65}},
                            {delete: 1, filter: {_id: 63}},
                        ],
                        nsInfo: [ns(collName), ns(otherCollName)],
                    }),
                );
                assert.eq(0, res.nErrors, "bulkWrite reported errors", {res});
            },
            expectedOps: [
                op("insert"),
                op("update"),
                op("replace"),
                op("delete"),
                op("insert", otherCollName),
                op("delete", otherCollName),
            ],
        });
    });

    it("closes a transaction mixing commands on two collections with a single event", function () {
        runTxnAndAssertEvents("mixed", {
            setup: () => assert.commandWorked(coll.insert({_id: 70, a: 0})),
            txnFn: () => {
                assert.commandWorked(sessionColl.updateOne({_id: 70}, {$set: {a: 1}}));
                assert.commandWorked(sessionOtherColl.insert({_id: 71}));
                assert.commandWorked(sessionColl.deleteOne({_id: 70}));
            },
            expectedOps: [op("update"), op("insert", otherCollName), op("delete")],
        });
    });

    it("emits no events for a transaction that is aborted after writing", function () {
        runAbortedTxnAndAssertNoEvents({
            cst,
            db: testDb,
            collName,
            streams,
            session,
            label: "abortAfterWrite",
            txnFn: () => {
                assert.commandWorked(sessionColl.insert({_id: 80}));
                assert.commandWorked(sessionOtherColl.insert({_id: 81}));
            },
        });
    });
});
