/**
 * Tests that, on a stream opted in with 'showErrorsAsEvents', a user stage which fails on a DDL
 * event ('drop', 'rename') produces an error event built from the smaller identity of such an
 * event, which has no 'documentKey', and that the stream then closes with the 'invalidate' event
 * as it does without a failure. A failure on the 'invalidate' event itself gives an error event, then the invalidate. Also
 * tests resuming with 'startAfter' from such an 'invalidate' event.
 *
 * Cases on a sharded cluster are in jstests/sharding/query/change_streams/.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   requires_fcv_91,
 *   assumes_against_mongod_not_mongos,
 *   do_not_run_in_whole_cluster_passthrough,
 *   do_not_run_in_whole_db_passthrough,
 *   do_not_wrap_aggregations_in_facets,
 *   uses_change_streams,
 *   requires_replication,
 * ]
 */
import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {describe, it} from "jstests/libs/mochalite.js";
import {
    assertUserPipelineErrorEvent,
    failOnOperationType,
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

describe("A failing user stage on a DDL event of a change stream", function () {
    const t = setUpChangeStreamTest(testDB, collName);

    const kDdlWrites = {
        drop: () => assert.commandWorked(testDB.runCommand({drop: collName})),
        rename: () => assert.commandWorked(t.coll.renameCollection(collName + "Renamed")),
    };

    for (const [operationType, write] of Object.entries(kDdlWrites)) {
        it(`returns an error event for a failing ${operationType} event, then the invalidate`, function () {
            const reference = t.open([]);
            const optedIn = t.open(failOnOperationType(operationType), kErrorsAsEventsOptIn);
            const control = t.open(failOnOperationType(operationType));

            t.insertDocs(["a"]);
            write();
            const [insert, ddlEvent, invalidate] = t.cst.getNextChanges(reference, 3);
            assert.eq(ddlEvent.operationType, operationType, ddlEvent);
            assert.eq(invalidate.operationType, "invalidate", invalidate);

            // The insert is not affected, and the DDL event has no document key.
            assert.eq(t.cst.getOneChange(optedIn)._id, insert._id);
            const errorEvent = t.cst.getOneChange(optedIn);
            assertUserPipelineErrorEvent(errorEvent, ddlEvent, {code: kFailureCode});
            assert(!errorEvent.hasOwnProperty("documentKey"), errorEvent);

            // The stream closes with the invalidate as it does without a failure.
            t.cst.assertNextChangesEqual({
                cursor: optedIn,
                // The failing stage adds the field the same way to every event it does not fail on.
                expectedChanges: [{...invalidate, sz: 0}],
                expectInvalidate: true,
            });

            // A stream that is not opted in fails with the original error.
            assert.throwsWithCode(() => t.cst.getNextChanges(control, 3), kFailureCode);
        });
    }

    it("returns an error event for a failing invalidate event, then the invalidate", function () {
        const reference = t.open([]);
        const optedIn = t.open(failOnOperationType("invalidate"), kErrorsAsEventsOptIn);
        const control = t.open(failOnOperationType("invalidate"));
        assert.commandWorked(testDB.runCommand({drop: collName}));
        const [dropEvent, invalidate] = t.cst.getNextChanges(reference, 2);
        assert.eq(invalidate.operationType, "invalidate", invalidate);

        // The drop event is not affected.
        assert.eq(t.cst.getOneChange(optedIn)._id, dropEvent._id);

        // The error event carries the token of the event before the invalidate, so that resuming
        // from it delivers the invalidate, which follows the error event.
        assertUserPipelineErrorEvent(
            t.cst.getOneChange(optedIn),
            {...invalidate, _id: dropEvent._id},
            {code: kFailureCode},
        );
        t.cst.assertNextChangesEqual({
            cursor: optedIn,
            expectedChanges: [invalidate],
            expectInvalidate: true,
        });

        // A stream that is not opted in fails with the original error.
        assert.throwsWithCode(() => t.cst.getNextChanges(control, 2), kFailureCode);
    });
});

describe("Resuming a change stream with startAfter from an invalidate event", function () {
    const t = setUpChangeStreamTest(testDB, collName);

    // Drops the collection, which invalidates a stream of it, and returns the invalidate event.
    // The collection is then recreated.
    function invalidateAndRecreate() {
        const reference = t.open([]);
        t.insertDocs(["a"]);
        assert.commandWorked(testDB.runCommand({drop: t.coll.getName()}));
        const [, , invalidate] = t.cst.getNextChanges(reference, 3);
        assert.eq(invalidate.operationType, "invalidate", invalidate);
        t.coll = assertDropAndRecreateCollection(testDB, collName);
        return invalidate;
    }

    it("opted in, reports a failure after the invalidate as an error event and continues", function () {
        const invalidate = invalidateAndRecreate();
        const reference = t.open([], {startAfter: invalidate._id});
        const optedIn = t.open(kFailing, {...kErrorsAsEventsOptIn, startAfter: invalidate._id});
        t.insertDocs([kFailingName, kGoodName]);
        const [failingEvent, goodEvent] = t.cst.getNextChanges(reference, 2);

        assertUserPipelineErrorEvent(t.cst.getOneChange(optedIn), failingEvent, {
            code: kFailureCode,
        });
        assert.eq(t.cst.getOneChange(optedIn)._id, goodEvent._id);
    });

    it("not opted in, fails with the original error after the invalidate", function () {
        const invalidate = invalidateAndRecreate();
        const control = t.open(kFailing, {startAfter: invalidate._id});
        t.insertDocs([kFailingName]);
        assert.throwsWithCode(() => t.cst.getOneChange(control), kFailureCode);
    });
});
