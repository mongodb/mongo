/**
 * Tests that, on a stream opted in with 'showErrorsAsEvents', a user stage which fails on events of
 * a transaction produces one error event per failing event, each with its own _id, and that the
 * same failure closes the cursor on a stream that is not opted in.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   requires_fcv_91,
 *   do_not_wrap_aggregations_in_facets,
 *   uses_change_streams,
 *   uses_transactions,
 *   requires_replication,
 * ]
 */
import {withTxnAndAutoRetryOnMongos} from "jstests/libs/auto_retry_transaction_in_sharding.js";
import {describe, it} from "jstests/libs/mochalite.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {
    assertEventsForNames,
    assertUserPipelineErrorEvent,
    itWhenEndOfTransactionIsUsable,
    kFailingName,
    kFailingUserStageError as kFailureCode,
    kFailingUserStagePipelines,
    kGoodName,
    kErrorsAsEventsOptIn,
    setUpChangeStreamTest,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";

skipTestIfErrorsAsEventsDisabled(db);

const testDB = db.getSiblingDB(jsTestName());
const collName = "test";
const kFailing = kFailingUserStagePipelines.addFields;

describe("A failing user stage on the events of a transaction", function () {
    const t = setUpChangeStreamTest(testDB, collName);

    it("returns one error event per failing event of a transaction", function () {
        const reference = t.open([]);
        const optedIn = t.open(kFailing, kErrorsAsEventsOptIn);
        const control = t.open(kFailing);

        const names = [kFailingName, kGoodName, kFailingName, kFailingName];
        const session = testDB.getMongo().startSession();
        const sessionColl = session.getDatabase(testDB.getName()).getCollection(collName);
        withTxnAndAutoRetryOnMongos(session, () => t.insertDocs(names, sessionColl), {
            readConcern: {level: "majority"},
        });
        session.endSession();

        const actual = t.cst.getNextChanges(optedIn, names.length);
        assertEventsForNames(actual, t.cst.getNextChanges(reference, names.length), names);
        const errorTokens = new Set(
            actual.filter((e) => e.operationType === "error").map((e) => e._id._data),
        );
        assert.eq(errorTokens.size, 3, "Each error event needs a distinct _id", {actual});
        assert.throwsWithCode(() => t.cst.getOneChange(control), kFailureCode);
    });

    // Commits a transaction which inserts one document per entry of 'names', with _ids from 1.
    function commitTransaction(names) {
        const session = testDB.getMongo().startSession();
        const sessionColl = session.getDatabase(testDB.getName()).getCollection(collName);
        withTxnAndAutoRetryOnMongos(session, () => t.insertDocs(names, sessionColl), {
            readConcern: {level: "majority"},
        });
        session.endSession();
    }

    // Commits a transaction of which some operations fail in the user stage, then resumes from each
    // of the error events with 'tokenOption', and checks that exactly the events after it are
    // returned: the failing ones again as error events, and the endOfTransaction once.
    function assertResumesFromErrorEvents(tokenOption) {
        const options = {showEndOfTransaction: "required"};
        const names = [kFailingName, kGoodName, kFailingName, kGoodName];
        const kNumEvents = names.length + 1;
        const optedIn = t.open(kFailing, {...kErrorsAsEventsOptIn, ...options});
        const reference = t.open([], options);
        commitTransaction(names);

        const events = t.cst.getNextChanges(optedIn, kNumEvents);
        const referenceEvents = t.cst.getNextChanges(reference, kNumEvents);
        assert.eq(
            events.map((event) => event._id._data),
            referenceEvents.map((event) => event._id._data),
            "An error event has the token of the event it replaces",
        );
        const errorEvents = events.filter((event) => event.operationType === "error");
        assert.eq(errorEvents.length, 2, events);
        assert.eq(events.at(-1).operationType, "endOfTransaction", events);

        for (const errorEvent of errorEvents) {
            const position = events.findIndex((event) => event._id._data === errorEvent._id._data);
            const expected = events.slice(position + 1);
            const resumed = t.open(kFailing, {
                ...kErrorsAsEventsOptIn,
                ...options,
                [tokenOption]: errorEvent._id,
            });
            const resumedEvents = t.cst.getNextChanges(resumed, expected.length);
            assert.eq(
                resumedEvents.map((event) => event._id._data),
                expected.map((event) => event._id._data),
                {errorEvent, resumedEvents, expected},
            );
            assert.eq(
                resumedEvents.map((event) => event.operationType),
                expected.map((event) => event.operationType),
            );
            t.cst.assertNoChange(resumed);
        }
    }

    for (const tokenOption of ["resumeAfter", "startAfter"]) {
        itWhenEndOfTransactionIsUsable(
            testDB,
            `resumes with ${tokenOption} from an error event of a transaction, and returns the rest once`,
            function () {
                runWithParamsAllNonConfigNodes(
                    testDB.getSiblingDB("admin"),
                    {allowEndOfTransaction: true},
                    () => assertResumesFromErrorEvents(tokenOption),
                );
            },
        );
    }
});
