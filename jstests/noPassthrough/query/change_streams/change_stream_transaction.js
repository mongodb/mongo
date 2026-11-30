/**
 * Confirms that change streams only see committed operations for prepared transactions.
 *
 * @tags: [
 *   assumes_stable_shard_list,
 * ]
 */

import {PrepareHelpers} from "jstests/core/txns/libs/prepare_helpers.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {
    isEndOfTransactionUsable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {isTimestamp} from "jstests/libs/timestamp_util.js";
import {setParametersOnAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

const dbName = "test";
const collName = "change_stream_transaction";

/**
 * This test sets an internal parameter in order to force transactions with more than 4
 * operations to span multiple oplog entries, making it easier to test that scenario.
 */
const maxOpsInOplogEntry = 4;

/**
 * Asserts that the expected operation type and documentKey are found on the change stream
 * cursor. Returns the change stream document.
 */
function assertWriteVisible(cst, cursor, operationType, documentKey) {
    const [changeDoc] = cst.getNextChanges(cursor, 1);
    assert.eq(operationType, changeDoc.operationType, changeDoc);
    if (operationType !== "endOfTransaction") {
        assert.eq(documentKey, changeDoc.documentKey, changeDoc);
    }
    return changeDoc;
}

/**
 * Asserts that the expected operation type and documentKey are found on the change stream
 * cursor. Pushes the corresponding resume token and change stream document to an array.
 */
function assertWriteVisibleWithCapture(
    cst,
    cursor,
    operationType,
    documentKey,
    changeList,
    expectedCommitTimestamp = null,
) {
    const changeDoc = assertWriteVisible(cst, cursor, operationType, documentKey);
    if (expectedCommitTimestamp !== null) {
        assert(changeDoc.hasOwnProperty("commitTimestamp"), changeDoc);
        assert.eq(changeDoc["commitTimestamp"], expectedCommitTimestamp, changeDoc);
    } else {
        assert(!changeDoc.hasOwnProperty("commitTimestamp"), changeDoc);
    }
    changeList.push(changeDoc);
}

describe("change streams only see committed operations for prepared transactions", function () {
    let rst;
    let db;
    let coll;
    let unwatchedColl;
    let endOfTransactionUsable;
    let prevAllowEndOfTransaction;

    before(function () {
        const replSetTestDescription = {nodes: 1};

        // TODO SERVER-140361: The v1 change stream reader emits legacy endOfTransaction events
        // only when the flag 'featureFlagEndOfTransactionChangeEvent' is on. The test expects the
        // current format, so the flag is off here.
        const setParameter = {featureFlagEndOfTransactionChangeEvent: false};
        if (
            !jsTest
                .options()
                .setParameters.hasOwnProperty("maxNumberOfTransactionOperationsInSingleOplogEntry")
        ) {
            // Configure the replica set to use our value for maxOpsInOplogEntry.
            setParameter.maxNumberOfTransactionOperationsInSingleOplogEntry = maxOpsInOplogEntry;
        } else {
            // The test is executing in a build variant that already defines its own override value
            // for maxNumberOfTransactionOperationsInSingleOplogEntry. Even though the build
            // variant's choice for this override won't test the same edge cases, the test should
            // still succeed.
        }
        replSetTestDescription.nodeOptions = {setParameter};

        rst = new ReplSetTest(replSetTestDescription);
        rst.startSet();
        rst.initiate();

        db = rst.getPrimary().getDB(dbName);
        coll = db.getCollection(collName);
        unwatchedColl = db.getCollection(collName + "_unwatched");

        // Collections must be created outside of any transaction.
        assert.commandWorked(db.createCollection(coll.getName()));
        assert.commandWorked(db.createCollection(unwatchedColl.getName()));

        // Whether the endOfTransaction event is produced. When the new synthesis feature is not
        // usable, the test still runs and simply does not expect the extra event.
        endOfTransactionUsable = isEndOfTransactionUsable(db);

        // The write path only records the end-of-transaction marker in the oplog when
        // 'allowEndOfTransaction' is set, and that marker is what the endOfTransaction event is
        // synthesized from. Keep it enabled for the whole test when the feature is usable, so that
        // every committed transaction is eligible.
        if (endOfTransactionUsable) {
            prevAllowEndOfTransaction = assert.commandWorked(
                db.adminCommand({getParameter: 1, allowEndOfTransaction: 1}),
            ).allowEndOfTransaction;
            setParametersOnAllNonConfigNodes(db.getMongo(), {allowEndOfTransaction: true});
        }
    });

    after(function () {
        if (endOfTransactionUsable) {
            setParametersOnAllNonConfigNodes(db.getMongo(), {
                allowEndOfTransaction: prevAllowEndOfTransaction,
            });
        }
        if (rst) {
            rst.stopSet();
        }
    });

    it("only sees committed operations", function () {
        const fcvDoc = db.adminCommand({getParameter: 1, featureCompatibilityVersion: 1});
        const is81OrHigher =
            MongoRunner.compareBinVersions(fcvDoc.featureCompatibilityVersion.version, "8.1") >= 0;

        // This function will return null for all versions < 8.1, because these won't emit the
        // "commitTimestamp" as part of the events of prepared transactions.
        const buildCommitTimestamp = (prepareTimestamp) => {
            assert(isTimestamp(prepareTimestamp), prepareTimestamp);
            return is81OrHigher ? prepareTimestamp : null;
        };

        const changeList = [];

        // Document ids used below, defined once so that the writes and the expected events cannot
        // drift apart.
        const noTxnDoc1 = {_id: "no-txn-doc-1"};
        const noTxnDoc2 = {_id: "no-txn-doc-2"};
        const noTxnDoc3 = {_id: "no-txn-doc-3"};
        const noTxnDoc4 = {_id: "no-txn-doc-4"};
        const txn1Doc1 = {_id: "txn1-doc-1"};
        const txn1Doc2 = {_id: "txn1-doc-2"};
        const txn2Doc1 = {_id: "txn2-doc-1"};
        const txn2Doc2 = {_id: "txn2-doc-2"};
        const txn1UnwatchedDoc = {_id: "txn1-doc-unwatched-collection"};
        const txn3UnwatchedDoc = {_id: "txn3-doc-unwatched-collection"};

        withChangeStreamTest(db, (cst) => {
            // Open a change stream on the test collection. Opt the stream in to endOfTransaction
            // events only when the feature is usable; "whenAvailable" so that ineligible
            // transactions cannot cause a failure.
            const cursor = cst.startWatchingChanges({
                pipeline: [
                    {
                        $changeStream: {
                            showExpandedEvents: true,
                            showCommitTimestamp: true,
                            ...(endOfTransactionUsable
                                ? {showEndOfTransaction: "whenAvailable"}
                                : {}),
                        },
                    },
                ],
                collection: collName,
            });
            const resumeToken = cst.getResumeToken(cursor);

            // Insert a document and confirm that the change stream has it.
            assert.commandWorked(coll.insert(noTxnDoc1, {writeConcern: {w: "majority"}}));
            assertWriteVisibleWithCapture(cst, cursor, "insert", noTxnDoc1, changeList);

            // The transactions below are nested so that each session lives exactly for the span in
            // which its transaction is open. Sessions are independent, so the order in which they
            // are started does not affect the events observed on the change stream.
            withSession(db.getMongo(), (session3) => {
                const sessionDb3 = session3.getDatabase(dbName);
                session3.startTransaction({readConcern: {level: "majority"}});

                withSession(db.getMongo(), (session2) => {
                    const sessionDb2 = session2.getDatabase(dbName);
                    const sessionColl2 = sessionDb2[collName];
                    session2.startTransaction({readConcern: {level: "majority"}});

                    withSession(db.getMongo(), (session1) => {
                        const sessionDb1 = session1.getDatabase(dbName);
                        const sessionColl1 = sessionDb1[collName];
                        session1.startTransaction({readConcern: {level: "majority"}});

                        // Insert two documents under each transaction and confirm no change stream
                        // updates.
                        assert.commandWorked(sessionColl1.insert([txn1Doc1, txn1Doc2]));
                        assert.commandWorked(sessionColl2.insert([txn2Doc1, txn2Doc2]));
                        // No changes are expected from the above operations. However, we are
                        // deliberately not calling 'assertNoChange' here to avoid stalling the test
                        // for some seconds. Instead, we execute some more commands that produce no
                        // changes and then call 'assertNoChange' for all of them at once, still
                        // expecting no changes for any of the buffered operations.

                        // Update one document under each transaction and confirm no change stream
                        // updates.
                        assert.commandWorked(sessionColl1.update(txn1Doc1, {$set: {updated: 1}}));
                        assert.commandWorked(sessionColl2.update(txn2Doc1, {$set: {updated: 1}}));

                        // Update and then remove the second doc under each transaction and confirm
                        // no change stream events are seen.
                        assert.commandWorked(
                            sessionColl1.update(txn1Doc2, {$set: {"update-before-delete": 1}}),
                        );
                        assert.commandWorked(
                            sessionColl2.update(txn2Doc2, {$set: {"update-before-delete": 1}}),
                        );
                        assert.commandWorked(sessionColl1.remove(txn1Doc2));
                        assert.commandWorked(sessionColl2.remove(txn2Doc2));

                        // Perform a write to the 'session1' transaction in a collection that is not
                        // being watched by the change stream. We do not expect to see this write in
                        // the change stream either now or on commit.
                        assert.commandWorked(
                            sessionDb1[unwatchedColl.getName()].insert(txn1UnwatchedDoc),
                        );

                        // Perform a write to the 'session3' transaction in a collection that is not
                        // being watched by the change stream. We do not expect to see this write in
                        // the change stream either now or on commit.
                        assert.commandWorked(
                            sessionDb3[unwatchedColl.getName()].insert(txn3UnwatchedDoc),
                        );
                        cst.assertNoChange(cursor);

                        // Perform a write outside of a transaction and confirm that the change
                        // stream sees only this write.
                        assert.commandWorked(
                            coll.insert(noTxnDoc2, {writeConcern: {w: "majority"}}),
                        );
                        assertWriteVisibleWithCapture(cst, cursor, "insert", noTxnDoc2, changeList);

                        const prepareTimestampTxn1 = PrepareHelpers.prepareTransaction(session1);

                        assert.commandWorked(
                            coll.insert(noTxnDoc3, {writeConcern: {w: "majority"}}),
                        );
                        assertWriteVisibleWithCapture(cst, cursor, "insert", noTxnDoc3, changeList);

                        //
                        // Commit first transaction and confirm expected changes.
                        //
                        assert.commandWorked(
                            PrepareHelpers.commitTransaction(session1, prepareTimestampTxn1),
                        );
                        [
                            ["insert", txn1Doc1],
                            ["insert", txn1Doc2],
                            ["update", txn1Doc1],
                            ["update", txn1Doc2],
                            ["delete", txn1Doc2],
                        ].forEach(([opType, id]) => {
                            assertWriteVisibleWithCapture(
                                cst,
                                cursor,
                                opType,
                                id,
                                changeList,
                                buildCommitTimestamp(prepareTimestampTxn1),
                            );
                        });
                        if (endOfTransactionUsable) {
                            assertWriteVisibleWithCapture(
                                cst,
                                cursor,
                                "endOfTransaction",
                                {},
                                changeList,
                                buildCommitTimestamp(prepareTimestampTxn1),
                            );
                        }
                    });

                    // Transition the second transaction to prepared. We skip capturing the prepare
                    // timestamp as it is not required for abortTransaction_forTesting().
                    PrepareHelpers.prepareTransaction(session2);
                    cst.assertNoChange(cursor);

                    assert.commandWorked(coll.insert(noTxnDoc4, {writeConcern: {w: "majority"}}));
                    assertWriteVisibleWithCapture(cst, cursor, "insert", noTxnDoc4, changeList);

                    //
                    // Abort second transaction.
                    //
                    session2.abortTransaction_forTesting();
                });

                withSession(db.getMongo(), (session4) => {
                    const sessionDb4 = session4.getDatabase(dbName);
                    const sessionColl4 = sessionDb4[collName];
                    session4.startTransaction({readConcern: {level: "majority"}});

                    // Perform enough writes to fill up one applyOps.
                    const txn4Inserts = Array.from({length: maxOpsInOplogEntry}, (_, index) => ({
                        _id: {name: "txn4-doc", index: index},
                    }));
                    txn4Inserts.forEach(function (doc) {
                        sessionColl4.insert(doc);
                    });

                    // Perform enough writes to an unwatched collection to fill up a second
                    // applyOps. We specifically want to test the case where a multi-applyOps
                    // transaction has no relevant updates in its final applyOps.
                    txn4Inserts.forEach(function (doc) {
                        assert.commandWorked(sessionDb4[unwatchedColl.getName()].insert(doc));
                    });

                    withSession(db.getMongo(), (session5) => {
                        const sessionDb5 = session5.getDatabase(dbName);
                        const sessionColl5 = sessionDb5[collName];
                        session5.startTransaction({readConcern: {level: "majority"}});

                        // Perform enough writes to span 3 applyOps entries.
                        const txn5Inserts = Array.from(
                            {length: 3 * maxOpsInOplogEntry},
                            (_, index) => ({_id: {name: "txn5-doc", index: index}}),
                        );
                        txn5Inserts.forEach(function (doc) {
                            assert.commandWorked(sessionColl5.insert(doc));
                        });

                        //
                        // Prepare and commit transaction 5.
                        //
                        const prepareTimestampTxn5 = PrepareHelpers.prepareTransaction(session5);
                        cst.assertNoChange(cursor);
                        assert.commandWorked(
                            PrepareHelpers.commitTransaction(session5, prepareTimestampTxn5),
                        );
                        txn5Inserts.forEach(function (doc) {
                            assertWriteVisibleWithCapture(
                                cst,
                                cursor,
                                "insert",
                                doc,
                                changeList,
                                buildCommitTimestamp(prepareTimestampTxn5),
                            );
                        });
                        if (endOfTransactionUsable) {
                            assertWriteVisibleWithCapture(
                                cst,
                                cursor,
                                "endOfTransaction",
                                {},
                                changeList,
                                buildCommitTimestamp(prepareTimestampTxn5),
                            );
                        }
                    });

                    //
                    // Commit transaction 4 without preparing.
                    //
                    session4.commitTransaction();
                    txn4Inserts.forEach(function (doc) {
                        assertWriteVisibleWithCapture(cst, cursor, "insert", doc, changeList);
                    });
                    if (endOfTransactionUsable) {
                        assertWriteVisibleWithCapture(
                            cst,
                            cursor,
                            "endOfTransaction",
                            {},
                            changeList,
                        );
                    } else {
                        cst.assertNoChange(cursor);
                    }
                });

                // Test that the change stream returns the expected set of documents at each point
                // captured by this test, and not any additional events.
                const resumeCursor = cst.startWatchingChanges({
                    pipeline: [
                        {
                            $changeStream: {
                                startAfter: resumeToken,
                                showExpandedEvents: true,
                                ...(endOfTransactionUsable
                                    ? {showEndOfTransaction: "whenAvailable"}
                                    : {}),
                            },
                        },
                    ],
                    collection: collName,
                });
                for (let i = 0; i < changeList.length; ++i) {
                    const expectedChangeDoc = changeList[i];
                    const actualChangeDoc = assertWriteVisible(
                        cst,
                        resumeCursor,
                        expectedChangeDoc.operationType,
                        expectedChangeDoc.documentKey,
                    );
                    assert.eq(expectedChangeDoc._id, actualChangeDoc._id);
                }
                cst.assertNoChange(resumeCursor);

                //
                // Prepare and commit the third transaction and confirm that there are no visible
                // changes.
                //
                const prepareTimestampTxn3 = PrepareHelpers.prepareTransaction(session3);
                cst.assertNoChange(cursor);

                assert.commandWorked(
                    PrepareHelpers.commitTransaction(session3, prepareTimestampTxn3),
                );
                cst.assertNoChange(cursor);

                assert.commandWorked(db.dropDatabase());
            });
        });
    });
});
