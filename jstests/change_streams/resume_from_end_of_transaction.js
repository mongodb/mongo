/**
 * Tests that a change stream will correctly resume from endOfTransaction event.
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
import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {before, describe} from "jstests/libs/mochalite.js";
import {
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

describe("resume from endOfTransaction event", function () {
    const collName = "change_stream_resume_from_end_of_transaction";
    const txnOptions = {
        readConcern: {level: "snapshot"},
        writeConcern: {w: "majority"},
    };

    let coll;

    before(function () {
        coll = assertDropAndRecreateCollection(db, collName);
    });

    itWhenEndOfTransactionIsUsable(
        db,
        "resumes correctly from each event, including the endOfTransaction event",
        function () {
            // The write path only records the end-of-transaction accounting metadata in the oplog
            // when 'allowEndOfTransaction' is set, and that metadata is what the endOfTransaction
            // event is synthesized from. Enable it for the whole test, so that it is on while the
            // streams are opened (which selects their synthesis behavior), while the transaction
            // commits, and while the events are read. A stream opened with
            // 'showEndOfTransaction: "required"' while the parameter is off would otherwise fail
            // its getMores with a non-resumable ChangeStreamFatalError.
            runWithParamsAllNonConfigNodes(db, {allowEndOfTransaction: true}, () => {
                withChangeStreamTest(db, (cst) => {
                    const openStream = (resumeAfter) =>
                        cst.startWatchingChanges({
                            pipeline: [
                                {
                                    $changeStream: {
                                        showEndOfTransaction: "required",
                                        showExpandedEvents: true,
                                        ...(resumeAfter ? {resumeAfter} : {}),
                                    },
                                },
                            ],
                            collection: collName,
                        });

                    const changeStreamCursor = openStream();

                    withSession(
                        db.getMongo(),
                        (session) => {
                            // Create the collection handle before starting the transaction. In
                            // sharded passthroughs, accessing db[collname] may attempt to
                            // implicitly shard the collection, which is not allowed in a txn.
                            const sessionColl = session.getDatabase(db.getName())[collName];

                            withTxnAndAutoRetryOnMongos(
                                session,
                                () => {
                                    assert.commandWorked(sessionColl.insert({_id: 1, a: 0}));
                                    assert.commandWorked(sessionColl.insert({_id: 2, a: 0}));
                                },
                                txnOptions,
                            );
                        },
                        {causalConsistency: false},
                    );

                    const expectedOperationTypes = ["insert", "insert", "endOfTransaction"];
                    const events = [];

                    const getNextEventAndCheckType = function (expectedOperationType) {
                        const [event] = cst.getNextChanges(changeStreamCursor, 1);
                        assert.eq(event.operationType, expectedOperationType);
                        events.push(event);
                    };

                    for (let operationType of expectedOperationTypes) {
                        getNextEventAndCheckType(operationType);
                    }

                    // Write one document after the transaction, so that later we can confirm that
                    // resuming after the EOT event works.
                    assert.commandWorked(coll.insert({_id: 3, a: 0}));
                    getNextEventAndCheckType("insert");

                    const getNextEvent = function (resumeToken) {
                        const resumeCursor = openStream(resumeToken);
                        const [event] = cst.getNextChanges(resumeCursor, 1);
                        return event;
                    };

                    // Test that the resumed stream will produce the EOT event, and that we can
                    // successfully resume from that EOT.
                    for (let i = 0; i + 1 < events.length; i += 1) {
                        const nextEvent = getNextEvent(events[i]._id);
                        assert.eq(nextEvent, events[i + 1]);
                    }
                });
            });
        },
    );

    itWhenEndOfTransactionIsUsable(
        db,
        "resuming from the endOfTransaction event requires 'showEndOfTransaction'",
        function () {
            runWithParamsAllNonConfigNodes(db, {allowEndOfTransaction: true}, () => {
                withChangeStreamTest(db, (cst) => {
                    const openStream = (showEndOfTransaction, resumeAfter) =>
                        cst.startWatchingChanges({
                            pipeline: [
                                {
                                    $changeStream: {
                                        ...(showEndOfTransaction ? {showEndOfTransaction} : {}),
                                        showExpandedEvents: true,
                                        ...(resumeAfter ? {resumeAfter} : {}),
                                    },
                                },
                            ],
                            collection: collName,
                        });

                    const initialCursor = openStream("required");

                    withSession(
                        db.getMongo(),
                        (session) => {
                            const sessionColl = session.getDatabase(db.getName())[collName];
                            withTxnAndAutoRetryOnMongos(
                                session,
                                () => {
                                    assert.commandWorked(sessionColl.insert({_id: 10, a: 0}));
                                },
                                txnOptions,
                            );
                        },
                        {causalConsistency: false},
                    );

                    const events = cst.getNextChanges(initialCursor, 2);
                    assert.eq(events[0].operationType, "insert");
                    assert.eq(events[1].operationType, "endOfTransaction");
                    const eotResumeToken = events[1]._id;

                    // Give a stream resumed after the EOT event something to advance to. Without
                    // end-of-transaction synthesis that token is never observed, so the stream
                    // cannot prove the resume point was present and must fail.
                    assert.commandWorked(coll.insert({_id: 11, a: 0}));

                    const error = assert.throwsWithCode(() => {
                        const cursorWithoutEOT = openStream(undefined, eotResumeToken);
                        // The resume point may be rejected when the stream is opened, or only once
                        // it reads the event following the token.
                        assert.soon(() => {
                            cst.getNextBatch(cursorWithoutEOT);
                            return false;
                        }, "the stream resumed without 'showEndOfTransaction' did not fail");
                    }, ErrorCodes.ChangeStreamFatalError);
                    assert(
                        error.message.includes("cannot resume stream"),
                        "unexpected error message when resuming from the endOfTransaction token",
                        {error},
                    );

                    // Opting into synthesis with 'whenAvailable' makes the same token resumable.
                    const cursorWhenAvailable = openStream("whenAvailable", eotResumeToken);
                    const [event] = cst.getNextChanges(cursorWhenAvailable, 1);
                    assert.eq(event.operationType, "insert");
                    assert.eq(event.fullDocument._id, 11);
                });
            });
        },
    );
});
