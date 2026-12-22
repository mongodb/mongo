/**
 * showErrorsAsEvents: a user stage that fails ON the invalidate event produces an error event
 * attributed to it, and the reconstructed invalidate is still delivered after it. The database
 * is dropped so the test also runs in the whole-db passthrough.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   requires_fcv_91,
 *   # Clusterwide streams do not emit invalidate events, so a whole-cluster passthrough cannot
 *   # exercise this scenario.
 *   do_not_run_in_whole_cluster_passthrough,
 *   # The drop of a sharded collection produces a different, non-deterministic event sequence.
 *   assumes_unsharded_collection,
 *   uses_change_streams,
 *   requires_replication,
 * ]
 */
import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    withChangeStreamTest,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";

skipTestIfErrorsAsEventsDisabled(db);

describe("showErrorsAsEvents invalidate attribution", function () {
    let testDB;
    let coll;

    beforeEach(function () {
        testDB = db.getSiblingDB(jsTestName());
        coll = assertDropAndRecreateCollection(testDB, "test");
    });

    it("a user-stage failure on the invalidate is converted, then the invalidate is delivered", function () {
        withChangeStreamTest(testDB, (cst) => {
            // Fails ONLY on the invalidate event: $cond evaluates the $divide branch just for
            // it, and dividing by the 'invalidate' string throws. Every other event passes.
            const userStage = {
                $match: {
                    $expr: {
                        $cond: [
                            {$eq: ["$operationType", "invalidate"]},
                            {$divide: [1, "$operationType"]},
                            true,
                        ],
                    },
                },
            };

            const cursor = cst.startWatchingChanges({
                pipeline: [{$changeStream: {showErrorsAsEvents: true}}, userStage],
                collection: coll.getName(),
            });

            assert.commandWorked(coll.insertOne({_id: 1}));

            // Dropping the database invalidates the stream: the drop passes the user stage, the
            // invalidate fails it, and the error event is delivered before the invalidate.
            assert.commandWorked(testDB.dropDatabase());

            // Every mode sees the collection's own drop: the whole-db passthrough filters the stream
            // to this collection, so dropDatabase is never delivered.
            const changes = cst.assertNextChangesEqual({
                cursor,
                expectedChanges: [
                    {
                        operationType: "insert",
                        ns: {db: testDB.getName(), coll: coll.getName()},
                        documentKey: {_id: 1},
                        fullDocument: {_id: 1},
                    },
                    {operationType: "drop", ns: {db: testDB.getName(), coll: coll.getName()}},
                ],
            });
            assert.eq(changes.length, 2);

            const errorEvent = cst.getOneChange(cursor);
            assert.eq(errorEvent.operationType, "error", "unexpected operationType", {errorEvent});
            assert.eq(errorEvent.error.source, "user-pipeline");

            // The reconstructed invalidate is still delivered, and the stream ends.
            const deliveredInvalidate = cst.getOneChange(cursor, true /* expectInvalidate */);

            // The error event is keyed just before the invalidate, so the two tokens differ.
            assert.neq(
                bsonWoCompare(errorEvent._id, deliveredInvalidate._id),
                0,
                "error event must not reuse the invalidate's token",
                {errorEvent, deliveredInvalidate},
            );

            // Resuming from the error event still delivers the invalidate.
            const resumed = cst.startWatchingChanges({
                pipeline: [
                    {$changeStream: {showErrorsAsEvents: true, resumeAfter: errorEvent._id}},
                ],
                collection: coll.getName(),
            });
            const [resumedInvalidate] = cst.assertNextChangesEqual({
                cursor: resumed,
                expectedChanges: [{operationType: "invalidate"}],
                expectInvalidate: true,
            });
            assert.eq(
                resumedInvalidate._id,
                deliveredInvalidate._id,
                "unexpected invalidate on resume",
                {
                    resumedInvalidate,
                    deliveredInvalidate,
                },
            );
        });
    });

    it("resuming from the error event delivers the invalidate when the drop is filtered out", function () {
        withChangeStreamTest(testDB, (cst) => {
            // Filters out the drop, and fails only on the invalidate.
            const userStage = {
                $match: {
                    $expr: {
                        $cond: [
                            {$eq: ["$operationType", "invalidate"]},
                            {$divide: [1, "$operationType"]},
                            {$ne: ["$operationType", "drop"]},
                        ],
                    },
                },
            };

            const cursor = cst.startWatchingChanges({
                pipeline: [{$changeStream: {showErrorsAsEvents: true}}, userStage],
                collection: coll.getName(),
            });

            assert.commandWorked(testDB.dropDatabase());

            const errorEvent = cst.getOneChange(cursor);
            assert.eq(errorEvent.operationType, "error", "unexpected operationType", {errorEvent});
            const deliveredInvalidate = cst.getOneChange(cursor, true /* expectInvalidate */);

            // On a router the drop never reaches the resume check, so the invalidate must stand in
            // for it rather than a resume-gap event being reported.
            const resumed = cst.startWatchingChanges({
                pipeline: [
                    {$changeStream: {showErrorsAsEvents: true, resumeAfter: errorEvent._id}},
                    {$match: {operationType: {$ne: "drop"}}},
                ],
                collection: coll.getName(),
            });
            const [resumedInvalidate] = cst.assertNextChangesEqual({
                cursor: resumed,
                expectedChanges: [{operationType: "invalidate"}],
                expectInvalidate: true,
            });
            assert.eq(
                resumedInvalidate._id,
                deliveredInvalidate._id,
                "unexpected invalidate on resume",
                {
                    resumedInvalidate,
                    deliveredInvalidate,
                },
            );
        });
    });
});
