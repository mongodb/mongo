/**
 * Tests that, on a stream opted in with 'showErrorsAsEvents', a user stage that fails on an event
 * produces an error event in place of that event, and that the same failure closes the cursor on a
 * stream that is not opted in. The same failures in stages run on the router are in
 * error_events_user_stage_router.js.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   requires_fcv_91,
 *   do_not_wrap_aggregations_in_facets,
 *   uses_change_streams,
 *   requires_replication,
 * ]
 */
import {describe, it} from "jstests/libs/mochalite.js";
import {
    assertEventsForNames,
    assertUserPipelineErrorEvent,
    ChangeStreamWatchMode,
    kFailingName,
    kFailingUserStageError as kFailureCode,
    kFailingUserStagePipelines,
    kGoodName,
    kErrorsAsEventsOptIn,
    setUpChangeStreamTest,
    watchModeToString,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";

skipTestIfErrorsAsEventsDisabled(db);

const testDB = db.getSiblingDB(jsTestName());
const collName = "test";
const kFailing = kFailingUserStagePipelines.addFields;

describe("A failing user stage on a change stream", function () {
    const t = setUpChangeStreamTest(testDB, collName);

    for (const [stageKind, failingPipeline] of Object.entries(kFailingUserStagePipelines)) {
        it(`returns an error event for a failing ${stageKind}, and the stream continues`, function () {
            const reference = t.open([]);
            const optedIn = t.open(failingPipeline, kErrorsAsEventsOptIn);
            const control = t.open(failingPipeline);

            t.insertDocs([kFailingName, kGoodName]);
            const [failingEvent, goodEvent] = t.cst.getNextChanges(reference, 2);

            assertUserPipelineErrorEvent(t.cst.getOneChange(optedIn), failingEvent, {
                code: kFailureCode,
            });
            const next = t.cst.getOneChange(optedIn);
            assert.eq(next._id, goodEvent._id, {stageKind, next});

            // A stream that is not opted in closes with the original error.
            assert.throwsWithCode(() => t.cst.getOneChange(control), kFailureCode);
        });
    }

    it("returns good and failing events interleaved in oplog order", function () {
        const names = [kGoodName, kFailingName, kGoodName, kFailingName, kFailingName, kGoodName];
        const reference = t.open([]);
        const optedIn = t.open(kFailing, kErrorsAsEventsOptIn);
        t.insertDocs(names);
        assertEventsForNames(
            t.cst.getNextChanges(optedIn, names.length),
            t.cst.getNextChanges(reference, names.length),
            names,
        );
    });

    for (const match of [
        {operationType: "insert"},
        {error: {$exists: false}},
        {"error.source": {$ne: "user-pipeline"}},
    ]) {
        it(`does not pass the error event to a later ${tojsononeline(match)}`, function () {
            const reference = t.open([]);
            const optedIn = t.open([...kFailing, {$match: match}], kErrorsAsEventsOptIn);
            t.insertDocs([kFailingName, kGoodName]);
            const [failingEvent, goodEvent] = t.cst.getNextChanges(reference, 2);
            assertUserPipelineErrorEvent(t.cst.getOneChange(optedIn), failingEvent, {
                code: kFailureCode,
            });
            assert.eq(t.cst.getOneChange(optedIn)._id, goodEvent._id, {match});
        });
    }

    it("returns a failing last event in the getMore that reads it", function () {
        const reference = t.open([]);
        const optedIn = t.open(kFailing, kErrorsAsEventsOptIn);
        t.insertDocs([kFailingName]);
        const [failingEvent] = t.cst.getNextChanges(reference, 1);

        // No later event is written, so only the getMore that reads the failing event can return
        // it.
        assert.soon(() => t.cst.getNextBatch(optedIn).nextBatch.length > 0);
        assert.eq(optedIn.nextBatch.length, 1, optedIn);
        assertUserPipelineErrorEvent(optedIn.nextBatch[0], failingEvent, {code: kFailureCode});
    });

    it("closes the stream with showErrorsAsEvents: false", function () {
        const cursor = t.open(kFailing, {showErrorsAsEvents: false});
        t.insertDocs([kFailingName]);
        assert.throwsWithCode(() => t.cst.getOneChange(cursor), kFailureCode);
    });

    it("changes neither events nor _ids when no event fails", function () {
        const notOptedIn = t.open(kFailing);
        const optedIn = t.open(kFailing, kErrorsAsEventsOptIn);
        t.insertDocs([kGoodName, kGoodName, kGoodName]);
        assert.commandWorked(t.coll.update({_id: 1}, {$set: {x: 1}}));
        assert.commandWorked(t.coll.remove({_id: 2}));
        assert.eq(t.cst.getNextChanges(optedIn, 5), t.cst.getNextChanges(notOptedIn, 5));
    });
});

// The same failures on a stream of a whole database and of a whole cluster, which go through other
// paths than a stream of a collection do. The router's own monitoring stream inherits the option.
for (const watchMode of [ChangeStreamWatchMode.kDb, ChangeStreamWatchMode.kCluster]) {
    describe(`A failing user stage on a ${watchModeToString(watchMode)} change stream`, function () {
        const t = setUpChangeStreamTest(testDB, collName, watchMode);

        for (const [stageKind, failingPipeline] of Object.entries(kFailingUserStagePipelines)) {
            it(`returns an error event for a failing ${stageKind}, and the stream continues`, function () {
                const reference = t.open([]);
                const optedIn = t.open(failingPipeline, kErrorsAsEventsOptIn);
                const control = t.open(failingPipeline);

                t.insertDocs([kFailingName, kGoodName]);
                const [failingEvent, goodEvent] = t.cst.getNextChanges(reference, 2);

                assertUserPipelineErrorEvent(t.cst.getOneChange(optedIn), failingEvent, {
                    code: kFailureCode,
                });
                assert.eq(t.cst.getOneChange(optedIn)._id, goodEvent._id);

                // A stream that is not opted in closes with the original error.
                assert.throwsWithCode(() => t.cst.getOneChange(control), kFailureCode);
            });
        }
    });
}
