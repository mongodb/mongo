/**
 * showErrorsAsEvents with batched updateLookup: a user $match that does not depend on
 * 'fullDocument' is swapped below the updateLookup stage. When it throws on event E2 while E1 is
 * already buffered by updateLookup, E2's error event must be delivered AFTER E1 (stream order) and
 * the stream must continue.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   requires_fcv_91,
 *   multiversion_incompatible,
 *   requires_replication,
 *   uses_change_streams,
 * ]
 */
import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import {
    canonicalizeEventForTesting,
    ChangeStreamTest,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";

skipTestIfErrorsAsEventsDisabled(db);

describe("showErrorsAsEvents batched updateLookup ordering", function () {
    const collName = "test";

    let testDB;
    let testColl;
    let cst;

    before(function () {
        testDB = db.getSiblingDB(jsTestName());
        // The error event's code and message depend on the execution engine, and its shard
        // attribution on the topology, so they are only compared when the expected event lists
        // them. The 'error.source' label is always compared.
        const eventModifier = (event, expected) => {
            event = canonicalizeEventForTesting(event, expected);
            const expectedError = expected?.error ?? {};
            for (const field of ["code", "codeName", "message", "shardId"]) {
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

    it("delivers the buffered event before the failure of the next one", function () {
        testColl = assertDropAndRecreateCollection(testDB, collName);
        assert.commandWorked(testColl.insertMany([{_id: 1}, {_id: 0}, {_id: 2}]));

        // Throws for updatedFields.v == 0. '$expr' on 'updateDescription' is not rewritten into the
        // oplog scan, and the predicate does not reference 'fullDocument', so it swaps below
        // updateLookup. The failing $match is a user stage, so its error event is labelled
        // 'user-pipeline'; what is under test is the batching stage's deferral: E1, already
        // buffered by updateLookup when E2 fails, must be emitted before E2's error event.
        const pipeline = [
            {$match: {operationType: "update"}},
            {$match: {$expr: {$gt: [{$divide: [1, "$updateDescription.updatedFields.v"]}, 0]}}},
        ];
        const stream = cst.startWatchingChanges({
            pipeline: [
                {$changeStream: {fullDocument: "updateLookup", showErrorsAsEvents: true}},
                ...pipeline,
            ],
            collection: testColl.getName(),
        });

        assert.commandWorked(testColl.updateOne({_id: 1}, {$set: {v: 1}})); // E1: passes the $match
        assert.commandWorked(testColl.updateOne({_id: 0}, {$set: {v: 0}})); // E2: $divide by zero
        assert.commandWorked(testColl.updateOne({_id: 2}, {$set: {v: 2}})); // E3: passes

        const ns = {db: testDB.getName(), coll: testColl.getName()};
        cst.assertNextChangesEqual({
            cursor: stream,
            expectedChanges: [
                {operationType: "update", documentKey: {_id: 1}, fullDocument: {_id: 1, v: 1}, ns},
                {
                    operationType: "error",
                    documentKey: {_id: 0},
                    ns,
                    error: {source: "user-pipeline"},
                },
                {operationType: "update", documentKey: {_id: 2}, fullDocument: {_id: 2, v: 2}, ns},
            ],
        });
    });
});
