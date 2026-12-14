/**
 * Tests that transactions which are not eligible for endOfTransaction synthesis do not produce an
 * endOfTransaction event in a stream opened with 'showEndOfTransaction: "required"'.
 *
 * Covers committed read-only transactions, which write no oplog entries, and retryable writes, whose
 * oplog entries are not candidates for synthesis because they are not transactions. In both cases
 * the stream must reach a sentinel write without failing and without seeing an endOfTransaction
 * event.
 *
 * @tags: [
 *   assumes_read_preference_unchanged,
 *   assumes_stable_shard_list,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   requires_fcv_90,
 *   requires_majority_read_concern,
 *   requires_snapshot_read,
 *   uses_change_streams,
 *   uses_end_of_transaction_events,
 *   uses_transactions,
 * ]
 */

import {withTxnAndAutoRetryOnMongos} from "jstests/libs/auto_retry_transaction_in_sharding.js";
import {
    assertDropAndRecreateCollection,
    assertDropCollection,
} from "jstests/libs/collection_drop_recreate.js";
import {afterEach, beforeEach, describe} from "jstests/libs/mochalite.js";
import {
    collectUntilSentinel,
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {openEndOfTransactionStreams} from "jstests/libs/query/change_stream_end_of_transaction_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

describe("no endOfTransaction events for ineligible transactions", function () {
    const collName = "end_of_transaction_ineligible";

    let coll;

    beforeEach(function () {
        coll = assertDropAndRecreateCollection(db, collName);
        assert.commandWorked(coll.insert({_id: 0, a: 0}));
        assert.commandWorked(coll.insert({_id: 1, a: 1}));
    });

    afterEach(function () {
        assertDropCollection(db, collName);
    });

    /**
     * Writes a sentinel and drains both streams up to it, asserting that no endOfTransaction event
     * was observed. Every document id in 'expectedUpdateIds' must appear in an update event, so that
     * a missing event cannot be mistaken for an absent endOfTransaction event.
     */
    function assertNoEndOfTransactionEvent(cst, streams, label, {expectedUpdateIds = []} = {}) {
        const sentinelId = {sentinel: label};
        assert.commandWorked(
            db[collName].insert({_id: sentinelId}, {writeConcern: {w: "majority"}}),
        );

        for (const [name, cursor] of Object.entries(streams)) {
            const events = collectUntilSentinel(cst, cursor, collName, sentinelId);
            const eotEvents = events.filter((event) => event.operationType === "endOfTransaction");
            assert.eq(0, eotEvents.length, `unexpected endOfTransaction event on ${name}`, {
                eotEvents,
                events,
            });
            for (const id of expectedUpdateIds) {
                assert(
                    events.some(
                        (event) =>
                            event.operationType === "update" &&
                            bsonWoCompare(event.documentKey._id, id) === 0,
                    ),
                    `expected update of ${id} on ${name}`,
                    {events},
                );
            }
        }
    }

    itWhenEndOfTransactionIsUsable(
        db,
        "does not emit an endOfTransaction event for a committed read-only transaction",
        function () {
            // Open the required stream while the write path is enabled, as it is for tests that
            // observe endOfTransaction events.
            runWithParamsAllNonConfigNodes(db, {allowEndOfTransaction: true}, () => {
                withChangeStreamTest(db, (cst) => {
                    const streams = openEndOfTransactionStreams(cst, db, collName);

                    withSession(
                        db.getMongo(),
                        (session) => {
                            const sessionColl = session.getDatabase(db.getName())[collName];
                            withTxnAndAutoRetryOnMongos(
                                session,
                                () => assert.eq(1, sessionColl.countDocuments({_id: 0})),
                                {
                                    readConcern: {level: "snapshot"},
                                    writeConcern: {w: "majority"},
                                },
                            );
                        },
                        {causalConsistency: false},
                    );

                    assertNoEndOfTransactionEvent(cst, streams, "readOnly");
                });
            });
        },
    );

    itWhenEndOfTransactionIsUsable(
        db,
        "does not emit an endOfTransaction event for retryable writes",
        function () {
            runWithParamsAllNonConfigNodes(db, {allowEndOfTransaction: true}, () => {
                withChangeStreamTest(db, (cst) => {
                    const streams = openEndOfTransactionStreams(cst, db, collName);

                    withSession(
                        db.getMongo(),
                        (session) => {
                            const sessionColl = session.getDatabase(db.getName())[collName];
                            // The shell's findAndModify helper assigns a txnNumber on sessions with
                            // retryWrites, so these writes use internal retryable transactions.
                            assert(
                                sessionColl.findAndModify({
                                    query: {_id: 0},
                                    update: {$set: {a: 10}},
                                    new: true,
                                }),
                            );
                            assert(
                                sessionColl.findAndModify({
                                    query: {_id: 1},
                                    update: {$set: {a: 11}},
                                    new: true,
                                }),
                            );
                        },
                        {causalConsistency: false, retryWrites: true},
                    );

                    assertNoEndOfTransactionEvent(cst, streams, "retryable", {
                        expectedUpdateIds: [0, 1],
                    });
                });
            });
        },
    );
});
