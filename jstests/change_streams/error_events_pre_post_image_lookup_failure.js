/**
 * showErrorsAsEvents with the pre-/post-image enrichment stages: a failure of the stage's own
 * image lookup (not a missing image) is converted to an operationType:"error" event labelled
 * 'internal-pipeline', and the stream continues with the events after the failed one.
 *
 * The image lookups are in-process, which the 'failCommand' failpoint cannot reach, so the
 * server-side 'failChangeStreamPreImageLookup' / 'failChangeStreamPostImageLookup' failpoints
 * inject the failures.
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

describe("showErrorsAsEvents pre-/post-image lookup failures", function () {
    const collName = "test";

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

    // The image lookups of the opted-in stream fail once via the failpoint: the first update's
    // failure is converted to an error event, and the second update is delivered normally.
    for (const {name, imageOption, failPoint, imageField, imageValue} of [
        {
            name: "pre-image",
            imageOption: {fullDocumentBeforeChange: "whenAvailable"},
            failPoint: "failChangeStreamPreImageLookup",
            imageField: "fullDocumentBeforeChange",
            imageValue: {_id: 2},
        },
        {
            name: "post-image",
            imageOption: {fullDocument: "whenAvailable"},
            failPoint: "failChangeStreamPostImageLookup",
            imageField: "fullDocument",
            imageValue: {_id: 2, v: 2},
        },
    ]) {
        it(`converts a ${name} lookup failure into an error event and continues`, function () {
            testColl = assertDropAndRecreateCollection(testDB, collName);
            // Enable pre-image recording, so the image lookups have a source to fail on.
            assert.commandWorked(
                testDB.runCommand({
                    collMod: testColl.getName(),
                    changeStreamPreAndPostImages: {enabled: true},
                }),
            );
            assert.commandWorked(testColl.insertMany([{_id: 1}, {_id: 2}]));

            const stream = cst.startWatchingChanges({
                pipeline: [{$changeStream: {showErrorsAsEvents: true, ...imageOption}}],
                collection: testColl.getName(),
            });

            withFailPointForAllShardsAndMongos({
                conn: testDB.getMongo(),
                failPointName: failPoint,
                failPointMode: {times: 1},
                callback: () => {
                    assert.commandWorked(testColl.updateOne({_id: 1}, {$set: {v: 1}})); // E1: fails
                    assert.commandWorked(testColl.updateOne({_id: 2}, {$set: {v: 2}})); // E2: succeeds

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
                                [imageField]: imageValue,
                                ns,
                            },
                        ],
                    });
                },
            });
        });

        it(`fails the stream closed on a ${name} lookup failure when not opted in`, function () {
            testColl = assertDropAndRecreateCollection(testDB, collName);
            assert.commandWorked(
                testDB.runCommand({
                    collMod: testColl.getName(),
                    changeStreamPreAndPostImages: {enabled: true},
                }),
            );
            assert.commandWorked(testColl.insertOne({_id: 1}));

            const stream = cst.startWatchingChanges({
                pipeline: [{$changeStream: imageOption}],
                collection: testColl.getName(),
            });

            withFailPointForAllShardsAndMongos({
                conn: testDB.getMongo(),
                failPointName: failPoint,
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
    }
});
