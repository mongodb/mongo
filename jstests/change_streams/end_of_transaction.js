/**
 * Tests that a change stream will correctly generate endOfTransaction event for unprepared
 * transactions.
 * @tags: [
 *   uses_transactions,
 *   requires_fcv_90,
 *   requires_majority_read_concern,
 *   requires_snapshot_read,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   featureFlagChangeStreamReaderV2,
 *   uses_end_of_transaction_events,
 *   assumes_stable_shard_list,
 * ]
 */

import {withTxnAndAutoRetryOnMongos} from "jstests/libs/auto_retry_transaction_in_sharding.js";
import {
    assertDropAndRecreateCollection,
    assertDropCollection,
} from "jstests/libs/collection_drop_recreate.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {
    assertNoEventsAfterEndOfTransaction,
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

describe("endOfTransaction events for unprepared transactions", function () {
    const mainCollName = "change_stream_end_of_transaction";
    const otherCollName = "change_stream_end_of_transaction_2";
    const otherDbName = "change_stream_end_of_transaction_db";
    const otherDbCollName = "someColl";

    let coll;
    let session;
    let sessionDb;
    let sessionColl;
    let sessionOtherColl;
    let sessionOtherDbColl;

    before(function () {
        coll = assertDropAndRecreateCollection(db, mainCollName);
        assertDropAndRecreateCollection(db, otherCollName);
        assertDropAndRecreateCollection(db.getSiblingDB(otherDbName), otherDbCollName);

        session = db.getMongo().startSession({causalConsistency: false});

        // Create these variables before starting the transaction. In sharded passthroughs,
        // accessing db[collname] may attempt to implicitly shard the collection, which is not
        // allowed in a txn.
        sessionDb = session.getDatabase(db.getName());
        sessionColl = sessionDb[coll.getName()];
        sessionOtherColl = sessionDb[otherCollName];
        sessionOtherDbColl = session.getDatabase(otherDbName)[otherDbCollName];
    });

    after(function () {
        session.endSession();
        assertDropCollection(db, coll.getName());
        assertDropCollection(db, otherCollName);
        assertDropCollection(db.getSiblingDB(otherDbName), otherDbCollName);
    });

    itWhenEndOfTransactionIsUsable(
        db,
        "generates endOfTransaction events for the collection and whole-db streams",
        function () {
            // A 'required' stream needs the parameter enabled from the time it is opened through
            // the last getMore, and the write path only records the accounting metadata while it
            // is enabled. Set the value explicitly instead of relying on the default.
            runWithParamsAllNonConfigNodes(db, {allowEndOfTransaction: true}, () => {
                withChangeStreamTest(db, (cst) => {
                    const collChangeStream = cst.startWatchingChanges({
                        pipeline: [
                            {
                                $changeStream: {
                                    showEndOfTransaction: "required",
                                    showExpandedEvents: true,
                                },
                            },
                            {$project: {"lsid.uid": 0, "operationDescription.lsid.uid": 0}},
                        ],
                        collection: coll,
                        doNotModifyInPassthroughs: true,
                    });

                    const dbChangeStream = cst.startWatchingChanges({
                        pipeline: [
                            {
                                $changeStream: {
                                    showEndOfTransaction: "required",
                                    showExpandedEvents: true,
                                },
                            },
                            {$project: {"lsid.uid": 0, "operationDescription.lsid.uid": 0}},
                        ],
                        collection: 1,
                        doNotModifyInPassthroughs: true,
                    });

                    const txnOptions = {
                        readConcern: {level: "snapshot"},
                        writeConcern: {w: "majority"},
                    };

                    const txnNumbers = [];

                    // First transaction only affects main collection.
                    withTxnAndAutoRetryOnMongos(
                        session,
                        () => {
                            assert.commandWorked(sessionColl.insert({_id: 1, a: 0}));
                        },
                        txnOptions,
                    );
                    txnNumbers.push(session.getTxnNumber_forTesting());

                    // Second transaction only affects other collection.
                    withTxnAndAutoRetryOnMongos(
                        session,
                        () => {
                            assert.commandWorked(sessionOtherColl.insert({_id: 2, a: 0}));
                        },
                        txnOptions,
                    );
                    txnNumbers.push(session.getTxnNumber_forTesting());

                    // Third transaction affects both collections.
                    withTxnAndAutoRetryOnMongos(
                        session,
                        () => {
                            assert.commandWorked(sessionColl.insert({_id: 3, a: 0}));
                            assert.commandWorked(sessionOtherColl.insert({_id: 3, a: 0}));
                        },
                        txnOptions,
                    );
                    txnNumbers.push(session.getTxnNumber_forTesting());

                    // Fourth transaction affects the other db.
                    withTxnAndAutoRetryOnMongos(
                        session,
                        () => {
                            assert.commandWorked(sessionOtherDbColl.insert({_id: 4, a: 0}));
                        },
                        txnOptions,
                    );
                    txnNumbers.push(session.getTxnNumber_forTesting());

                    // Drop the collection. This will trigger an "invalidate" event at the end of the
                    // collection-wide stream.
                    assert.commandWorked(db.runCommand({drop: coll.getName()}));

                    function insertEvent(collName, txnId) {
                        const docId = txnId + 1;
                        return {
                            documentKey: {_id: docId},
                            fullDocument: {_id: docId, a: 0},
                            ns: {db: db.getName(), coll: collName},
                            operationType: "insert",
                            lsid: session.getSessionId(),
                            txnNumber: txnNumbers[txnId],
                        };
                    }

                    function endOfTransactionEvent(txnId) {
                        return {
                            operationType: "endOfTransaction",
                            operationDescription: {
                                lsid: session.getSessionId(),
                                txnNumber: txnNumbers[txnId],
                            },
                            lsid: session.getSessionId(),
                            txnNumber: txnNumbers[txnId],
                        };
                    }

                    function dropEvent(collName) {
                        return {
                            operationType: "drop",
                            ns: {db: db.getName(), coll: collName},
                        };
                    }

                    // Define the set of changes expected for the single-collection case per the
                    // operations above.
                    const expectedChangesColl = [
                        insertEvent(coll.getName(), 0),
                        endOfTransactionEvent(0),
                        insertEvent(coll.getName(), 2),
                        endOfTransactionEvent(2),
                        dropEvent(coll.getName()),
                        {operationType: "invalidate"},
                    ];

                    const expectedChangesDb = [
                        insertEvent(coll.getName(), 0),
                        endOfTransactionEvent(0),
                        insertEvent(otherCollName, 1),
                        endOfTransactionEvent(1),
                        insertEvent(coll.getName(), 2),
                        insertEvent(otherCollName, 2),
                        endOfTransactionEvent(2),
                        dropEvent(coll.getName()),
                    ];

                    const collChanges = cst.assertNextChangesEqualWithDeploymentAwareness({
                        cursor: collChangeStream,
                        expectedChanges: expectedChangesColl,
                        expectInvalidate: true,
                    });
                    assertNoEventsAfterEndOfTransaction(collChanges);
                    const dbChanges = cst.assertNextChangesEqualWithDeploymentAwareness({
                        cursor: dbChangeStream,
                        expectedChanges: expectedChangesDb,
                        expectInvalidate: false,
                    });
                    assertNoEventsAfterEndOfTransaction(dbChanges);
                });
            });
        },
    );
});
