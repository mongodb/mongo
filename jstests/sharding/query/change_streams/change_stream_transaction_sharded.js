// Confirms that change streams only see committed operations for sharded transactions.
// Also validates that the 'commitTimestamp' field of qualifying change stream events is
// present. The 'commitTimestamp' field for DML events in prepared transactions is only
// emitted if the change stream is opened with the 'showCommitTimestamp' flag.
// @tags: [
//   requires_sharding,
//   requires_fcv_90,
//   uses_change_streams,
//   uses_multi_shard_transaction,
//   uses_transactions,
//   assumes_stable_shard_list,
//   featureFlagChangeStreamReaderV2,
// ]
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {
    isEndOfTransactionUsable,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {isTimestamp} from "jstests/libs/timestamp_util.js";

const dbName = "test";
const collName = "change_stream_transaction_sharded";

let st;
let db;
let coll;
let endOfTransactionUsable;

/**
 * Asserts that the expected changes are found on the change stream cursor. Pushes the
 * corresponding change stream document (with resume token) to an array. When expected
 * changes are provided for both shards, we must assume that either shard's changes could
 * come first or that they are interleaved via applyOps index. This is because a cross shard
 * transaction may commit at a different cluster time on each shard, which impacts the
 * ordering of the change stream.
 */
function assertWritesVisibleWithCapture(
    cst,
    cursor,
    expectedChangesShard1,
    expectedChangesShard2,
    changeCaptureListShard1,
    changeCaptureListShard2,
    expectCommitTimestamp = false,
) {
    function assertChangeEqualWithCapture(changeDoc, expectedChange, changeCaptureList) {
        assert.eq(expectedChange.operationType, changeDoc.operationType);
        assert.eq(expectedChange._id, changeDoc.documentKey._id);
        changeCaptureList.push(changeDoc);
    }

    // Verify that all commit timestamps are identical.
    let commitTimestamp = null;
    const assertCommitTimestamp = (changeDoc) => {
        if (expectCommitTimestamp) {
            assert(
                changeDoc.hasOwnProperty("commitTimestamp"),
                "expecting doc to have a 'commitTimestamp' field",
                {changeDoc},
            );
            assert(
                isTimestamp(changeDoc["commitTimestamp"]),
                "expecting 'commitTimestamp' field to be a timestamp",
                {changeDoc},
            );
            if (commitTimestamp === null) {
                commitTimestamp = changeDoc["commitTimestamp"];
            } else {
                assert.eq(
                    commitTimestamp,
                    changeDoc["commitTimestamp"],
                    "expecting equal commitTimestamps",
                    {
                        commitTimestamp,
                        changeDoc,
                    },
                );
            }
        }
    };

    // Cross-shard transaction, and "endOfTransaction" events are enabled.
    const expectEndOfTransaction =
        expectedChangesShard1.length && expectedChangesShard2.length && endOfTransactionUsable;

    while (expectedChangesShard1.length || expectedChangesShard2.length) {
        const [changeDoc] = cst.getNextChanges(cursor, 1);

        if (changeDoc.documentKey.shard === 1) {
            assert(expectedChangesShard1.length);
            assertChangeEqualWithCapture(
                changeDoc,
                expectedChangesShard1[0],
                changeCaptureListShard1,
            );
            expectedChangesShard1.shift();
        } else {
            assert.eq(2, changeDoc.documentKey.shard);
            assert(expectedChangesShard2.length);
            assertChangeEqualWithCapture(
                changeDoc,
                expectedChangesShard2[0],
                changeCaptureListShard2,
            );
            expectedChangesShard2.shift();
        }
        assertCommitTimestamp(changeDoc);
    }

    if (expectEndOfTransaction) {
        const [changeDoc] = cst.getNextChanges(cursor, 1);
        assert.eq("endOfTransaction", changeDoc.operationType, changeDoc);
    }

    cst.assertNoChange(cursor);
}

/**
 * Iterates over a list of changes and returns the index of the change whose resume token is
 * higher than that of 'changeDoc'. It is expected that 'changeList' entries at this index
 * and beyond will be included in a change stream resumed at 'changeDoc._id'.
 */
function getPostTokenChangeIndex(changeDoc, changeList) {
    for (let i = 0; i < changeList.length; ++i) {
        if (changeDoc._id._data < changeList[i]._id._data) {
            return i;
        }
    }

    return changeList.length;
}

/**
 * Confirms that the change represented by 'changeDoc' exists in 'shardChangeList' at index
 * 'changeListIndex'.
 */
function shardHasDocumentAtChangeListIndex(changeDoc, shardChangeList, changeListIndex) {
    assert(changeListIndex < shardChangeList.length);

    const expectedChangeDoc = shardChangeList[changeListIndex];
    assert.eq(changeDoc, expectedChangeDoc);
    assert.eq(
        expectedChangeDoc.documentKey,
        changeDoc.documentKey,
        tojson(changeDoc) + ", " + tojson(expectedChangeDoc),
    );
}

/**
 * Tests that the change stream returns the expected set of documents when resumed from each
 * point captured by 'changeList'.
 */
function confirmResumeForChangeList(cst, changeList, changeListShard1, changeListShard2) {
    for (let i = 0; i < changeList.length; ++i) {
        const resumeDoc = changeList[i];
        let indexShard1 = getPostTokenChangeIndex(resumeDoc, changeListShard1);
        let indexShard2 = getPostTokenChangeIndex(resumeDoc, changeListShard2);
        const resumeCursor = cst.startWatchingChanges({
            pipeline: [
                {
                    $changeStream: {
                        startAfter: resumeDoc._id,
                        showExpandedEvents: true,
                        showCommitTimestamp: true,
                        ...(endOfTransactionUsable ? {showEndOfTransaction: "required"} : {}),
                    },
                },
            ],
            collection: collName,
        });

        while (indexShard1 + indexShard2 < changeListShard1.length + changeListShard2.length) {
            const [changeDoc] = cst.getNextChanges(resumeCursor, 1);

            if (changeDoc.operationType === "endOfTransaction") {
                continue;
            }

            if (changeDoc.documentKey.shard === 1) {
                shardHasDocumentAtChangeListIndex(changeDoc, changeListShard1, indexShard1++);
            } else {
                assert.eq(2, changeDoc.documentKey.shard);
                shardHasDocumentAtChangeListIndex(changeDoc, changeListShard2, indexShard2++);
            }
        }

        // The resume stream emits the endOfTransaction event for the cross-shard transaction when
        // the resume point precedes it; consume it before asserting that nothing else follows.
        if (endOfTransactionUsable) {
            const batch = cst.getNextBatch(resumeCursor).nextBatch;
            if (batch.length > 0) {
                assert.eq(1, batch.length, {batch});
                assert.eq("endOfTransaction", batch[0].operationType, {batch});
            }
        }

        cst.assertNoChange(resumeCursor);

        // Close this resume stream (and the original stream, which is no longer needed) before
        // opening the next one, so that cursors are not accumulated until the end of the test.
        cst.cleanUp();
    }
}

describe("change streams only see committed operations for sharded transactions", function () {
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

        // TODO SERVER-140361: Remove 'featureFlagEndOfTransactionChangeEvent: false' (and the
        // corresponding mongos option below) once the legacy 'featureFlagEndOfTransactionChangeEvent'
        // flag and its implementation are removed. Disabling it here prevents the v1 change stream
        // reader from emitting legacy 'endOfTransaction' events, which this test does not expect.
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
                configOptions: {
                    setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
                },
                mongosOptions: {
                    setParameter: {
                        ...eotParams,
                        featureFlagEndOfTransactionChangeEvent: false,
                    },
                },
            },
        });

        const mongosConn = st.s;
        assert.commandWorked(
            mongosConn.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
        );
        assert.commandWorked(
            mongosConn.getDB(dbName).getCollection(collName).createIndex({shard: 1}),
        );

        // Shard the test collection and split it into two chunks: one that contains all {shard: 1}
        // documents and one that contains all {shard: 2} documents.
        st.shardColl(
            collName,
            {shard: 1} /* shard key */,
            {shard: 2} /* split at */,
            {shard: 2} /* move the chunk containing {shard: 2} to its own shard */,
            dbName,
            true,
        );
        // Seed each chunk with an initial document.
        assert.commandWorked(
            mongosConn
                .getDB(dbName)
                .getCollection(collName)
                .insert({shard: 1}, {writeConcern: {w: "majority"}}),
        );
        assert.commandWorked(
            mongosConn
                .getDB(dbName)
                .getCollection(collName)
                .insert({shard: 2}, {writeConcern: {w: "majority"}}),
        );

        db = mongosConn.getDB(dbName);
        coll = db.getCollection(collName);

        // Whether the endOfTransaction event is produced. When the new synthesis feature is not
        // usable, the test still runs and simply does not expect the extra event.
        endOfTransactionUsable = isEndOfTransactionUsable(db);
    });

    after(function () {
        if (st) {
            st.stop();
        }
    });

    it("sees only committed operations and resumes consistently", function () {
        const changeListShard1 = [];
        const changeListShard2 = [];

        withChangeStreamTest(db, (cst) => {
            const cursor = cst.startWatchingChanges({
                pipeline: [
                    {
                        $changeStream: {
                            showExpandedEvents: true,
                            showCommitTimestamp: true,
                            ...(endOfTransactionUsable ? {showEndOfTransaction: "required"} : {}),
                        },
                    },
                ],
                collection: collName,
            });

            // Insert a document and confirm that the change stream has it.
            assert.commandWorked(
                coll.insert({shard: 1, _id: "no-txn-doc-1"}, {writeConcern: {w: "majority"}}),
            );
            assertWritesVisibleWithCapture(
                cst,
                cursor,
                [{operationType: "insert", _id: "no-txn-doc-1"}],
                [],
                changeListShard1,
                changeListShard2,
            );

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
                    assert.commandWorked(
                        sessionColl1.insert([
                            {shard: 1, _id: "txn1-doc-1"},
                            {shard: 2, _id: "txn1-doc-2"},
                        ]),
                    );
                    assert.commandWorked(
                        sessionColl2.insert([
                            {shard: 1, _id: "txn2-doc-1"},
                            {shard: 2, _id: "txn2-doc-2"},
                        ]),
                    );

                    // Update one document under each transaction and confirm no change stream
                    // updates.
                    assert.commandWorked(
                        sessionColl1.update({shard: 1, _id: "txn1-doc-1"}, {$set: {"updated": 1}}),
                    );
                    assert.commandWorked(
                        sessionColl2.update({shard: 2, _id: "txn2-doc-2"}, {$set: {"updated": 1}}),
                    );

                    // Update and then remove second doc under each transaction.
                    assert.commandWorked(
                        sessionColl1.update(
                            {shard: 2, _id: "txn1-doc-2"},
                            {$set: {"update-before-delete": 1}},
                        ),
                    );
                    assert.commandWorked(
                        sessionColl2.update(
                            {shard: 1, _id: "txn2-doc-1"},
                            {$set: {"update-before-delete": 1}},
                        ),
                    );
                    assert.commandWorked(sessionColl1.remove({shard: 2, _id: "txn1-doc-2"}));
                    assert.commandWorked(sessionColl2.remove({shard: 1, _id: "txn2-doc-2"}));

                    // Perform a write outside of a transaction and confirm that the change stream
                    // sees only this write.
                    assert.commandWorked(
                        coll.insert(
                            {shard: 2, _id: "no-txn-doc-2"},
                            {writeConcern: {w: "majority"}},
                        ),
                    );
                    assertWritesVisibleWithCapture(
                        cst,
                        cursor,
                        [],
                        [{operationType: "insert", _id: "no-txn-doc-2"}],
                        changeListShard1,
                        changeListShard2,
                    );

                    // Perform a write outside of the transaction.
                    assert.commandWorked(
                        coll.insert(
                            {shard: 1, _id: "no-txn-doc-3"},
                            {writeConcern: {w: "majority"}},
                        ),
                    );
                    assertWritesVisibleWithCapture(
                        cst,
                        cursor,
                        [{operationType: "insert", _id: "no-txn-doc-3"}],
                        [],
                        changeListShard1,
                        changeListShard2,
                    );

                    // Commit first transaction and confirm that the change stream sees the changes
                    // expected from each shard.
                    assert.commandWorked(session1.commitTransaction_forTesting());
                    assertWritesVisibleWithCapture(
                        cst,
                        cursor,
                        [
                            {operationType: "insert", _id: "txn1-doc-1"},
                            {operationType: "update", _id: "txn1-doc-1"},
                        ],
                        [
                            {operationType: "insert", _id: "txn1-doc-2"},
                            {operationType: "update", _id: "txn1-doc-2"},
                            {operationType: "delete", _id: "txn1-doc-2"},
                        ],
                        changeListShard1,
                        changeListShard2,
                        true /* expectCommitTimestamp */,
                    );
                });

                // Perform a write outside of the transaction.
                assert.commandWorked(
                    coll.insert({shard: 2, _id: "no-txn-doc-4"}, {writeConcern: {w: "majority"}}),
                );

                // Abort second transaction and confirm that the change stream sees only the
                // previous non-transaction write.
                assert.commandWorked(session2.abortTransaction_forTesting());
                assertWritesVisibleWithCapture(
                    cst,
                    cursor,
                    [],
                    [{operationType: "insert", _id: "no-txn-doc-4"}],
                    changeListShard1,
                    changeListShard2,
                );
            });

            // Confirm that the sequence of events returned by the stream is consistent when
            // resuming from any point in the stream on either shard.
            confirmResumeForChangeList(cst, changeListShard1, changeListShard1, changeListShard2);
            confirmResumeForChangeList(cst, changeListShard2, changeListShard1, changeListShard2);
        });
    });
});
