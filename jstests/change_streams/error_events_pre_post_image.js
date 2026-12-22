/**
 * showErrorsAsEvents: the required-image carve-outs. The enrichment stages' lookup failures are
 * converted to error events, except when the user explicitly demanded the image: a missing
 * required image is that contract's failure signal and still closes the stream.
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
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    assertGetMoreFailsWithExpectedError,
    ChangeStreamTest,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";

skipTestIfErrorsAsEventsDisabled(db);

describe("showErrorsAsEvents required-image carve-outs", function () {
    const collName = "test";
    const options = {showErrorsAsEvents: true};

    let testDB;
    let testColl;
    let cst;

    before(function () {
        testDB = db.getSiblingDB(jsTestName());
        cst = new ChangeStreamTest(testDB);
    });

    // Pre-image recording stays disabled, so a required image is never available. (Deleting from
    // config.system.preimages instead would replicate a delete that secondaries cannot apply.)
    beforeEach(function () {
        testColl = assertDropAndRecreateCollection(testDB, collName);
        assert.commandWorked(testColl.insertOne({_id: 1}));
    });

    afterEach(function () {
        cst.cleanUp();
    });

    after(function () {
        testDB.getCollection(collName).drop();
    });

    // Both carve-outs share the same shape: the collection has pre-image recording disabled, so a
    // required image cannot be produced, and the stream must fail closed with NoMatchingDocument
    // rather than emit an error event.
    it("fullDocument: required + missing post-image closes the stream", function () {
        // 'fullDocument: required' computes the post-image from the pre-image, but pre-image
        // recording is not enabled on this collection, so the required post-image is missing.

        const stream = cst.startWatchingChanges({
            pipeline: [{$changeStream: {...options, fullDocument: "required"}}],
            collection: testColl.getName(),
        });

        assert.commandWorked(testColl.updateOne({_id: 1}, {$set: {x: 1}}));
        assertGetMoreFailsWithExpectedError({
            db: testDB,
            cursorId: stream.id,
            collName: testColl.getName(),
            expectedError: (error) => error.code === ErrorCodes.NoMatchingDocument,
            msg: "Expected the getMore to fail closed with NoMatchingDocument",
        });
    });

    it("fullDocumentBeforeChange: required + missing pre-image closes the stream", function () {
        // No pre-image is recorded for the update.
        const stream = cst.startWatchingChanges({
            pipeline: [{$changeStream: {...options, fullDocumentBeforeChange: "required"}}],
            collection: testColl.getName(),
        });

        assert.commandWorked(testColl.updateOne({_id: 1}, {$set: {y: 1}}));
        assertGetMoreFailsWithExpectedError({
            db: testDB,
            cursorId: stream.id,
            collName: testColl.getName(),
            expectedError: (error) => error.code === ErrorCodes.NoMatchingDocument,
            msg: "Expected the getMore to fail closed with NoMatchingDocument",
        });
    });
});
