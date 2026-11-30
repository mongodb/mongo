/**
 * Tests that a change stream sees the correct events for cross-shard transactions, including the
 * endOfTransaction event when the end-of-transaction feature is usable. The test also runs where the
 * feature is unavailable (v1 change stream suites, multiversion): the streams then return the
 * transaction's DML events only, without an endOfTransaction event.
 * @tags: [
 *   uses_transactions,
 *   requires_fcv_90,
 *   requires_sharding,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   uses_end_of_transaction_events,
 *   assumes_stable_shard_list,
 * ]
 */

import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {
    assertNoEventsAfterEndOfTransaction,
    isEndOfTransactionUsable,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

describe("endOfTransaction for a multi-shard transaction", function () {
    const collName = "change_stream_end_of_transaction";
    const coll2Name = "change_stream_end_of_transaction_2";

    let st;
    let db;
    let endOfTransactionUsable;

    before(function () {
        // The write path only records the end-of-transaction accounting metadata in the oplog when
        // 'allowEndOfTransaction' is enabled, and that metadata is what the endOfTransaction event
        // is synthesized from. 'allowEndOfTransaction' only exists in the current binaries: the
        // multiversion suites run some shards (and the mongos) on older binaries that reject the
        // parameter at startup, so only pass it when the end-of-transaction feature is available
        // (otherwise the test cases below do not expect the event anyway).
        const eotParams = isShowEndOfTransactionChangeStreamOptionAvailable()
            ? {allowEndOfTransaction: true}
            : {};

        // TODO SERVER-140361: The v1 change stream reader emits legacy endOfTransaction events only
        // when the flag 'featureFlagEndOfTransactionChangeEvent' is on. The test expects the current
        // format, so the flag is off here.
        st = new ShardingTest({
            shards: 2,
            rs: {
                nodes: 1,
                setParameter: {
                    ...eotParams,
                    writePeriodicNoops: true,
                    periodicNoopIntervalSecs: 1,
                    featureFlagEndOfTransactionChangeEvent: false,
                },
            },
            other: {
                // Periodic noops advance the config server's high water mark, so a cursor opened
                // there (e.g. for a whole-cluster stream, or while a dropped database's placement
                // is empty) does not stall.
                configOptions: {
                    setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
                },
                mongosOptions: {
                    setParameter: {
                        ...eotParams,
                    },
                },
            },
        });

        db = st.s.getDB(jsTestName());

        assertDropAndRecreateCollection(db, collName);
        assertDropAndRecreateCollection(db, coll2Name);

        st.shardColl(db[collName], {_id: 1}, {_id: 10}, {_id: 10});
        st.shardColl(db[coll2Name], {_id: 1}, {_id: 10}, {_id: 10});

        // Whether the endOfTransaction event is produced. When the new synthesis feature is not
        // usable (v1 change stream suites, or multiversion), the test still runs and simply does
        // not expect the extra event.
        endOfTransactionUsable = isEndOfTransactionUsable(db);
    });

    after(function () {
        st.stop();
    });

    it("returns the transaction's events on collection, session-filtered, and whole-db streams", function () {
        withChangeStreamTest(db, (cst) => {
            withSession(
                db.getMongo(),
                (session) => {
                    const collChangeStream = cst.startWatchingChanges({
                        pipeline: [
                            {
                                $changeStream: {
                                    showExpandedEvents: true,
                                    ...(endOfTransactionUsable
                                        ? {showEndOfTransaction: "required"}
                                        : {}),
                                },
                            },
                            {$project: {"lsid.uid": 0, "operationDescription.lsid.uid": 0}},
                        ],
                        collection: db[collName],
                        doNotModifyInPassthroughs: true,
                    });

                    const collSessionChangeStream = cst.startWatchingChanges({
                        pipeline: [
                            {
                                $changeStream: {
                                    showExpandedEvents: true,
                                    ...(endOfTransactionUsable
                                        ? {showEndOfTransaction: "required"}
                                        : {}),
                                },
                            },
                            {$match: {"lsid.id": session.getSessionId().id}},
                            {$project: {"lsid.uid": 0, "operationDescription.lsid.uid": 0}},
                        ],
                        collection: db[collName],
                        doNotModifyInPassthroughs: true,
                    });

                    const dbChangeStream = cst.startWatchingChanges({
                        pipeline: [
                            {
                                $changeStream: {
                                    showExpandedEvents: true,
                                    ...(endOfTransactionUsable
                                        ? {showEndOfTransaction: "required"}
                                        : {}),
                                },
                            },
                            {$project: {"lsid.uid": 0, "operationDescription.lsid.uid": 0}},
                        ],
                        collection: 1,
                        doNotModifyInPassthroughs: true,
                    });

                    // Create these variables before starting the transaction. In sharded
                    // passthroughs, accessing db[collname] may attempt to implicitly shard the
                    // collection, which is not allowed in a txn.
                    const sessionDb = session.getDatabase(db.getName());
                    const sessionColl = sessionDb[collName];
                    const sessionColl2 = sessionDb[coll2Name];

                    const txnOptions = {
                        readConcern: {level: "snapshot"},
                        writeConcern: {w: "majority"},
                    };

                    const txnNumbers = [];

                    // First transaction only affects the first collection
                    session.startTransaction(txnOptions);
                    assert.commandWorked(sessionColl.insert({_id: 1, a: 0}));
                    assert.commandWorked(sessionColl.insert({_id: 11, a: 0}));
                    session.commitTransaction_forTesting();
                    txnNumbers.push(session.getTxnNumber_forTesting());

                    // Second transaction only affects the other collection
                    session.startTransaction(txnOptions);
                    assert.commandWorked(sessionColl2.insert({_id: 2, a: 0}));
                    assert.commandWorked(sessionColl2.insert({_id: 12, a: 0}));
                    session.commitTransaction_forTesting();
                    txnNumbers.push(session.getTxnNumber_forTesting());

                    // Third transaction affects both collections
                    session.startTransaction(txnOptions);
                    assert.commandWorked(sessionColl.insert({_id: 3, a: 0}));
                    assert.commandWorked(sessionColl.insert({_id: 13, a: 0}));
                    assert.commandWorked(sessionColl2.insert({_id: 4, a: 0}));
                    assert.commandWorked(sessionColl2.insert({_id: 14, a: 0}));
                    session.commitTransaction_forTesting();
                    txnNumbers.push(session.getTxnNumber_forTesting());

                    const dbName = db.getName();
                    // Drop the database. This will trigger an "invalidate" event for all streams.
                    assert.commandWorked(db.runCommand({dropDatabase: 1}));

                    function insertEvent(collName, txnId, docId) {
                        return {
                            documentKey: {_id: docId},
                            fullDocument: {_id: docId, a: 0},
                            ns: {db: dbName, coll: collName},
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

                    // The endOfTransaction event is only synthesized when the feature is usable; in
                    // v1 change stream suites (and multiversion) the stream returns the transaction's
                    // DML events only.
                    const maybeEndOfTransaction = (txnId) =>
                        endOfTransactionUsable ? [endOfTransactionEvent(txnId)] : [];

                    function dropEvent(collName) {
                        return {
                            operationType: "drop",
                            ns: {db: dbName, coll: collName},
                        };
                    }

                    const expectedChangesCollSession = [
                        insertEvent(collName, 0, 1),
                        insertEvent(collName, 0, 11),
                        ...maybeEndOfTransaction(0),
                        insertEvent(collName, 2, 3),
                        insertEvent(collName, 2, 13),
                        ...maybeEndOfTransaction(2),
                    ];

                    const expectedChangesColl = expectedChangesCollSession.concat([
                        dropEvent(collName),
                        {operationType: "invalidate"},
                    ]);

                    const expectedChangesDb = [
                        insertEvent(collName, 0, 1),
                        insertEvent(collName, 0, 11),
                        ...maybeEndOfTransaction(0),
                        insertEvent(coll2Name, 1, 2),
                        insertEvent(coll2Name, 1, 12),
                        ...maybeEndOfTransaction(1),
                        insertEvent(collName, 2, 3),
                        insertEvent(collName, 2, 13),
                        insertEvent(coll2Name, 2, 4),
                        insertEvent(coll2Name, 2, 14),
                        ...maybeEndOfTransaction(2),
                        dropEvent(collName),
                        dropEvent(coll2Name),
                        {operationType: "dropDatabase", ns: {db: dbName}},
                        {operationType: "invalidate"},
                    ];

                    const collChanges = cst.assertNextChangesEqualUnordered({
                        cursor: collChangeStream,
                        expectedChanges: expectedChangesColl,
                        expectInvalidate: true,
                    });
                    assertNoEventsAfterEndOfTransaction(collChanges);

                    const collSessionChanges = cst.assertNextChangesEqualUnordered({
                        cursor: collSessionChangeStream,
                        expectedChanges: expectedChangesCollSession,
                        expectInvalidate: false,
                    });
                    assertNoEventsAfterEndOfTransaction(collSessionChanges);

                    const dbChanges = cst.assertNextChangesEqualUnordered({
                        cursor: dbChangeStream,
                        expectedChanges: expectedChangesDb,
                        expectInvalidate: true,
                    });
                    assertNoEventsAfterEndOfTransaction(dbChanges);
                },
                {causalConsistency: false},
            );
        });
    });
});
