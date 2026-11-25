/**
 * Tests that the DDL commands allowed inside a transaction (create and createIndexes) produce
 * change events carrying the transaction's lsid and txnNumber, followed by exactly one
 * endOfTransaction event, on both a collection stream and a whole-database stream.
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
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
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

describe("change events of DDL commands inside a transaction", function () {
    let testDb;
    let session;
    let sessionDb;
    let cst;
    let streams;
    let collName;
    let testNumber = 0;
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
        session = testDb.getMongo().startSession({causalConsistency: false});
        sessionDb = session.getDatabase(testDb.getName());
    });

    // 'create' needs a collection that does not exist yet, so every test watches a fresh name.
    beforeEach(function () {
        collName = `${jsTestName()}_coll${testNumber++}`;
        cst = new ChangeStreamTest(testDb);
        streams = openEndOfTransactionStreams(cst, testDb, collName);
    });

    afterEach(function () {
        cst.cleanUp();
    });

    after(function () {
        session.endSession();
        setParametersOnAllNonConfigNodes(db.getMongo(), {
            allowEndOfTransaction: prevAllowEndOfTransaction,
        });
    });

    function runTxnAndAssertEvents(label, {txnFn, expectedOps}) {
        // 'create' does not support snapshot read concern inside a transaction.
        const txnOptions = {readConcern: {level: "local"}, writeConcern: {w: "majority"}};
        const result = runTxnAndDrain({
            cst,
            db: testDb,
            collName,
            streams,
            session,
            label,
            txnFn,
            txnOptions,
        });
        assertTxnEvents(result.dbEvents, result, expectedOps, testDb.getName());
        assertTxnEvents(
            result.collEvents,
            result,
            expectedOps.filter((op) => op.coll === collName),
            testDb.getName(),
        );
        return result;
    }

    it("closes the transaction of a create", function () {
        runTxnAndAssertEvents("create", {
            txnFn: () => assert.commandWorked(sessionDb.createCollection(collName)),
            expectedOps: [{operationType: "create", coll: collName}],
        });
    });

    it("closes the transaction of a create followed by an insert", function () {
        runTxnAndAssertEvents("createInsert", {
            txnFn: () => {
                assert.commandWorked(sessionDb.createCollection(collName));
                assert.commandWorked(sessionDb[collName].insert({_id: 1}));
            },
            expectedOps: [
                {operationType: "create", coll: collName},
                {operationType: "insert", coll: collName},
            ],
        });
    });

    it("closes the transaction of a createIndexes on a collection created in the transaction", function () {
        runTxnAndAssertEvents("createIndexes", {
            txnFn: () => {
                assert.commandWorked(sessionDb.createCollection(collName));
                assert.commandWorked(sessionDb[collName].createIndex({x: 1}));
            },
            expectedOps: [
                {operationType: "create", coll: collName},
                {operationType: "createIndexes", coll: collName},
            ],
        });
    });

    it("closes the transaction of an implicit create from createIndexes", function () {
        runTxnAndAssertEvents("implicitCreate", {
            txnFn: () => assert.commandWorked(sessionDb[collName].createIndex({x: 1})),
            expectedOps: [
                {operationType: "create", coll: collName},
                {operationType: "createIndexes", coll: collName},
            ],
        });
    });

    /**
     * Runs 'txnFn' in a transaction that is expected to fail, and asserts that it produced no
     * change events, in particular no endOfTransaction event.
     */
    function runAbortedTxnAndAssertNoEventsOnCollName(label, {setup, txnFn}) {
        runAbortedTxnAndAssertNoEvents({
            cst,
            db: testDb,
            collName,
            streams,
            session,
            label,
            setup,
            txnFn,
        });
    }

    describe("DDL commands that are not allowed in a transaction", function () {
        it("aborts a transaction that creates a view", function () {
            runAbortedTxnAndAssertNoEventsOnCollName("createView", {
                txnFn: () =>
                    assert.commandFailedWithCode(
                        sessionDb.runCommand({
                            create: collName + "_view",
                            viewOn: collName,
                            pipeline: [],
                        }),
                        ErrorCodes.OperationNotSupportedInTransaction,
                    ),
            });
        });

        it("aborts a transaction that creates a time-series collection", function () {
            runAbortedTxnAndAssertNoEventsOnCollName("createTimeseries", {
                txnFn: () =>
                    assert.commandFailedWithCode(
                        sessionDb.runCommand({create: collName, timeseries: {timeField: "t"}}),
                        ErrorCodes.OperationNotSupportedInTransaction,
                    ),
            });
        });

        it("aborts a transaction that creates a collection that already exists", function () {
            runAbortedTxnAndAssertNoEventsOnCollName("createExisting", {
                setup: () => assert.commandWorked(testDb.createCollection(collName)),
                txnFn: () =>
                    assert.commandFailedWithCode(
                        sessionDb.runCommand({create: collName}),
                        ErrorCodes.NamespaceExists,
                    ),
            });
        });

        it("aborts a transaction that creates an index on an existing collection", function () {
            runAbortedTxnAndAssertNoEventsOnCollName("createIndexesExisting", {
                setup: () => assert.commandWorked(testDb.createCollection(collName)),
                txnFn: () =>
                    assert.commandFailedWithCode(
                        sessionDb.runCommand({
                            createIndexes: collName,
                            indexes: [{key: {x: 1}, name: "x_1"}],
                        }),
                        ErrorCodes.OperationNotSupportedInTransaction,
                    ),
            });
        });
    });

    it("closes the transaction of DDL and DML on two collections", function () {
        const otherCollName = collName + "_other";
        runTxnAndAssertEvents("ddlAndDml", {
            txnFn: () => {
                assert.commandWorked(sessionDb.createCollection(collName));
                assert.commandWorked(sessionDb[otherCollName].insert({_id: 1}));
                assert.commandWorked(sessionDb[collName].createIndex({x: 1}));
            },
            expectedOps: [
                {operationType: "create", coll: collName},
                // The insert implicitly creates the other collection inside the transaction.
                {operationType: "create", coll: otherCollName},
                {operationType: "insert", coll: otherCollName},
                {operationType: "createIndexes", coll: collName},
            ],
        });
    });
});
