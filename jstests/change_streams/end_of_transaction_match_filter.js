/**
 * Verifies that a user-level $match stage after $changeStream filters synthesized
 * endOfTransaction events on collection- and database-level streams, both by filtering them out
 * and by selecting them. The synthesis path tested here is the replica-set unwind stage rather
 * than the router's merge.
 *
 * The cases that filter the event out also open a control stream without the $match. Seeing the
 * endOfTransaction event on the control stream proves that it was synthesized, so its absence on
 * the filtered stream shows that the user pipeline filtered it out rather than that it was never
 * generated.
 *
 * @tags: [
 *   requires_fcv_90,
 *   requires_majority_read_concern,
 *   requires_snapshot_read,
 *   uses_change_streams,
 *   uses_transactions,
 *   uses_end_of_transaction_events,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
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
    collectUntilSentinel,
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

describe("user $match on endOfTransaction events", function () {
    const collName = jsTestName();

    let session;
    let sessionColl;

    before(function () {
        assertDropAndRecreateCollection(db, collName);
        session = db.getMongo().startSession({causalConsistency: false});
        // Create the session handles before starting a transaction: in sharded passthroughs,
        // touching db[collName] for the first time may implicitly shard the collection, which is
        // not allowed inside a transaction.
        sessionColl = session.getDatabase(db.getName())[collName];
    });

    after(function () {
        session.endSession();
        assertDropCollection(db, collName);
    });

    function openStreams(cst, collection) {
        const csStage = {showEndOfTransaction: "whenAvailable", showExpandedEvents: true};
        return {
            control: cst.startWatchingChanges({
                pipeline: [{$changeStream: csStage}],
                collection,
                doNotModifyInPassthroughs: true,
            }),
            filtered: cst.startWatchingChanges({
                pipeline: [{$changeStream: csStage}, {$match: {operationType: "insert"}}],
                collection,
                doNotModifyInPassthroughs: true,
            }),
        };
    }

    function openEotOnlyStream(cst, collection, extraMatch = {}) {
        return cst.startWatchingChanges({
            pipeline: [
                {
                    $changeStream: {
                        showEndOfTransaction: "whenAvailable",
                        showExpandedEvents: true,
                    },
                },
                {$match: {$and: [{operationType: "endOfTransaction"}, extraMatch]}},
            ],
            collection,
            doNotModifyInPassthroughs: true,
        });
    }

    function runInsertTxn(id) {
        withTxnAndAutoRetryOnMongos(
            session,
            () => assert.commandWorked(sessionColl.insert({_id: id})),
            {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}},
        );
        return {lsid: session.getSessionId(), txnNumber: session.getTxnNumber_forTesting()};
    }

    function assertMatchFiltersEndOfTransaction(cst, streams, label) {
        runInsertTxn(label);

        const sentinelId = `sentinel-${label}`;
        assert.commandWorked(
            db[collName].insert({_id: sentinelId}, {writeConcern: {w: "majority"}}),
        );

        // The control stream proves that the transaction was closed by an endOfTransaction event.
        const controlEvents = collectUntilSentinel(cst, streams.control, collName, sentinelId);
        assert.eq(2, controlEvents.length, {controlEvents});
        assert.eq("insert", controlEvents[0].operationType, {controlEvents});
        assert.eq("endOfTransaction", controlEvents[1].operationType, {controlEvents});

        // The user's $match admits inserts only, so the endOfTransaction event is never delivered.
        const filteredEvents = collectUntilSentinel(cst, streams.filtered, collName, sentinelId);
        assert.eq(1, filteredEvents.length, {filteredEvents});
        assert.eq("insert", filteredEvents[0].operationType, {filteredEvents});
        assert.eq(label, filteredEvents[0].documentKey._id, {filteredEvents});
    }

    itWhenEndOfTransactionIsUsable(db, "filters the event out of a collection stream", function () {
        runWithParamsAllNonConfigNodes(db, {allowEndOfTransaction: true}, () => {
            withChangeStreamTest(db, (cst) => {
                assertMatchFiltersEndOfTransaction(cst, openStreams(cst, collName), "collection");
            });
        });
    });

    itWhenEndOfTransactionIsUsable(db, "filters the event out of a database stream", function () {
        runWithParamsAllNonConfigNodes(db, {allowEndOfTransaction: true}, () => {
            withChangeStreamTest(db, (cst) => {
                assertMatchFiltersEndOfTransaction(cst, openStreams(cst, 1), "database");
            });
        });
    });

    function assertMatchSelectsEndOfTransaction(cst, cursor, label) {
        const first = runInsertTxn(`${label}-first`);
        const second = runInsertTxn(`${label}-second`);

        // Only endOfTransaction events pass the match, so the transactions' inserts are filtered
        // out and the second event bounds the read.
        const events = cst.getNextChanges(cursor, 2);
        assert.eq(2, events.length, {events});
        assert.eq("endOfTransaction", events[0].operationType, {events});
        assert.eq("endOfTransaction", events[1].operationType, {events});
        assert.eq(first.txnNumber, events[0].operationDescription.txnNumber, {events, first});
        assert.eq(second.txnNumber, events[1].operationDescription.txnNumber, {events, second});
    }

    function assertMatchSelectsEndOfTransactionByLsid(cst, cursor, label) {
        const targetLsid = session.getSessionId().id;
        const first = runInsertTxn(`${label}-first`);
        withSession(db.getMongo(), (otherSession) => {
            // Create the session handle before starting the transaction, as in 'before'.
            const otherSessionColl = otherSession.getDatabase(db.getName())[collName];
            withTxnAndAutoRetryOnMongos(
                otherSession,
                () => assert.commandWorked(otherSessionColl.insert({_id: `${label}-other`})),
                {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}},
            );
        });
        const second = runInsertTxn(`${label}-second`);

        // The other session's endOfTransaction event does not carry the matched lsid and is
        // filtered out, so the two events read are the target session's transactions.
        const events = cst.getNextChanges(cursor, 2);
        assert.eq(2, events.length, {events});
        assert.eq("endOfTransaction", events[0].operationType, {events});
        assert.eq("endOfTransaction", events[1].operationType, {events});
        assert.eq(0, bsonWoCompare(targetLsid, events[0].operationDescription.lsid.id), {events});
        assert.eq(0, bsonWoCompare(targetLsid, events[1].operationDescription.lsid.id), {events});
        assert.eq(first.txnNumber, events[0].operationDescription.txnNumber, {events, first});
        assert.eq(second.txnNumber, events[1].operationDescription.txnNumber, {events, second});
    }

    itWhenEndOfTransactionIsUsable(db, "matches EOT events on a collection stream", function () {
        runWithParamsAllNonConfigNodes(db, {allowEndOfTransaction: true}, () => {
            withChangeStreamTest(db, (cst) => {
                assertMatchSelectsEndOfTransaction(
                    cst,
                    openEotOnlyStream(cst, collName),
                    "eotColl",
                );
            });
        });
    });

    itWhenEndOfTransactionIsUsable(db, "matches EOT events on a database stream", function () {
        runWithParamsAllNonConfigNodes(db, {allowEndOfTransaction: true}, () => {
            withChangeStreamTest(db, (cst) => {
                assertMatchSelectsEndOfTransaction(cst, openEotOnlyStream(cst, 1), "eotDb");
            });
        });
    });

    itWhenEndOfTransactionIsUsable(db, "matches an EOT by its operationDescription", function () {
        runWithParamsAllNonConfigNodes(db, {allowEndOfTransaction: true}, () => {
            withChangeStreamTest(db, (cst) => {
                assertMatchSelectsEndOfTransactionByLsid(
                    cst,
                    openEotOnlyStream(cst, collName, {
                        "operationDescription.lsid.id": session.getSessionId().id,
                    }),
                    "eotLsid",
                );
            });
        });
    });
});
