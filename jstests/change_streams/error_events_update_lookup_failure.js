/**
 * showErrorsAsEvents with updateLookup: a failure of the updateLookup stage's own lookup (not a
 * user-stage failure) is converted to an operationType:"error" event labelled 'internal-pipeline',
 * and the stream continues with the events after the failed one.
 *
 * The lookup is an in-process internal pipeline, which the 'failCommand' failpoint cannot reach, so
 * the server-side 'failChangeStreamUpdateLookup' failpoint injects the failure.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   requires_fcv_91,
 *   multiversion_incompatible,
 *   assumes_unsharded_collection,
 *   uses_change_streams,
 *   requires_replication,
 * ]
 */
import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {withFailPointForAllShardsAndMongos} from "jstests/libs/fail_point_util.js";
import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import {
    assertGetMoreFailsWithExpectedError,
    canonicalizeEventForTesting,
    ChangeStreamTest,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";

skipTestIfErrorsAsEventsDisabled(db);

describe("showErrorsAsEvents updateLookup lookup failures", function () {
    const collName = "test";
    const kFailPoint = "failChangeStreamUpdateLookup";

    let testDB;
    let testColl;
    let cst;

    before(function () {
        testDB = db.getSiblingDB(jsTestName());
        // The error event's message is not asserted, and the shard attribution depends on the
        // topology, so they are not compared.
        const eventModifier = (event, expected) => {
            event = canonicalizeEventForTesting(event, expected);
            const expectedError = expected?.error ?? {};
            for (const field of ["message", "shardId"]) {
                if (!(field in expectedError)) {
                    delete event.error?.[field];
                }
            }
            return event;
        };
        cst = new ChangeStreamTest(testDB, {eventModifier});
    });

    afterEach(function () {
        cst.cleanUp();
    });

    after(function () {
        testDB.getCollection(collName).drop();
    });

    it("converts the lookup failure of an opted-in stream into an error event and continues", function () {
        testColl = assertDropAndRecreateCollection(testDB, collName);
        assert.commandWorked(testColl.insertMany([{_id: 1}, {_id: 2}]));

        const stream = cst.startWatchingChanges({
            pipeline: [{$changeStream: {fullDocument: "updateLookup", showErrorsAsEvents: true}}],
            collection: testColl.getName(),
        });

        // Fail exactly one lookup, so E1's lookup fails while E2's succeeds.
        withFailPointForAllShardsAndMongos({
            conn: testDB.getMongo(),
            failPointName: kFailPoint,
            failPointMode: {times: 1},
            callback: () => {
                assert.commandWorked(testColl.updateOne({_id: 1}, {$set: {v: 1}})); // E1: lookup fails
                assert.commandWorked(testColl.updateOne({_id: 2}, {$set: {v: 2}})); // E2: lookup succeeds

                const ns = {db: testDB.getName(), coll: testColl.getName()};
                cst.assertNextChangesEqual({
                    cursor: stream,
                    expectedChanges: [
                        {
                            operationType: "error",
                            documentKey: {_id: 1},
                            ns,
                            error: {
                                source: "internal-pipeline",
                                code: ErrorCodes.FailPointEnabled,
                                codeName: "FailPointEnabled",
                            },
                        },
                        {
                            operationType: "update",
                            documentKey: {_id: 2},
                            fullDocument: {_id: 2, v: 2},
                            ns,
                        },
                    ],
                });
            },
        });
    });

    it("fails the stream closed when not opted in", function () {
        testColl = assertDropAndRecreateCollection(testDB, collName);
        assert.commandWorked(testColl.insertOne({_id: 1}));

        const stream = cst.startWatchingChanges({
            pipeline: [{$changeStream: {fullDocument: "updateLookup"}}],
            collection: testColl.getName(),
        });

        withFailPointForAllShardsAndMongos({
            conn: testDB.getMongo(),
            failPointName: kFailPoint,
            callback: () => {
                assert.commandWorked(testColl.updateOne({_id: 1}, {$set: {v: 1}}));
                assertGetMoreFailsWithExpectedError({
                    db: testDB,
                    cursorId: stream.id,
                    collName: testColl.getName(),
                    expectedError: (error) => error.code === ErrorCodes.FailPointEnabled,
                    msg: "Expected the getMore to fail with the failpoint's error",
                });
            },
        });
    });
});
