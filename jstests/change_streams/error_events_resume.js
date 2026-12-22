/**
 * Tests resuming a change stream from the _id of an error event: the failing event is skipped
 * rather than reported again, and a stream that is not opted in re-evaluates it. Through mongos,
 * the same holds when the failing stage runs on the router. Resuming from a fragment is in
 * error_events_resume_fragment.js.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   requires_fcv_91,
 *   do_not_wrap_aggregations_in_facets,
 *   uses_change_streams,
 *   requires_replication,
 * ]
 */
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    assertUserPipelineErrorEvent,
    kFailingUserStageError,
    kFailingUserStagePipelines,
    kKeepOnRouter,
    kErrorsAsEventsOptIn,
    setUpChangeStreamTest,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";

skipTestIfErrorsAsEventsDisabled(db);

const testDB = db.getSiblingDB(jsTestName());
const collName = "test";
const kFailingPipeline = kFailingUserStagePipelines.addFields;
// A pipeline under which the failing event no longer fails.
const kFixedPipeline = [{$addFields: {sz: 1}}];

// Declares the collection and the change stream test of each test case of the calling describe.
function setUpStreams() {
    const state = setUpChangeStreamTest(testDB, collName);

    // Writes a failing document (_id 1) then a good one (_id 2), reads an error event for the first
    // from a stream opted in with 'failingPipeline', and returns {errorEvent, goodEvent}.
    state.setUpErrorEvent = function (failingPipeline) {
        const reference = state.open([]);
        const optedIn = state.open(failingPipeline, kErrorsAsEventsOptIn);
        assert.commandWorked(state.coll.insert({_id: 1, name: "fails"}));
        assert.commandWorked(state.coll.insert({_id: 2, name: {}}));
        const [failingEvent, goodEvent] = state.cst.getNextChanges(reference, 2);
        const errorEvent = state.cst.getOneChange(optedIn);
        assertUserPipelineErrorEvent(errorEvent, failingEvent, {code: kFailingUserStageError});
        return {errorEvent, goodEvent};
    };

    state.assertResumesAtGoodEvent = function (pipeline, options, goodEvent) {
        const next = state.cst.getOneChange(state.open(pipeline, options));
        assert.eq(next.operationType, "insert", next);
        assert.eq(next._id, goodEvent._id, {pipeline, options, next});
    };

    return state;
}

describe("Resuming a change stream from an error event", function () {
    const t = setUpStreams();
    let errorEvent;
    let goodEvent;

    beforeEach(function () {
        ({errorEvent, goodEvent} = t.setUpErrorEvent(kFailingPipeline));
    });

    it("opted in, does not report the failure again", function () {
        t.assertResumesAtGoodEvent(
            kFailingPipeline,
            {...kErrorsAsEventsOptIn, resumeAfter: errorEvent._id},
            goodEvent,
        );
    });

    it("with a pipeline that no longer fails, returns the next event", function () {
        t.assertResumesAtGoodEvent(
            kFixedPipeline,
            {...kErrorsAsEventsOptIn, resumeAfter: errorEvent._id},
            goodEvent,
        );
    });

    it("not opted in, fails again with the original error", function () {
        assert.throwsWithCode(
            () => t.cst.getOneChange(t.open(kFailingPipeline, {resumeAfter: errorEvent._id})),
            kFailingUserStageError,
        );
    });

    for (const tokenOption of ["resumeAfter", "startAfter"]) {
        for (const [optedIn, options] of [
            [false, {}],
            [true, kErrorsAsEventsOptIn],
        ]) {
            it(`accepts the error event's _id as ${tokenOption}, ${optedIn ? "opted in" : "not opted in"}`, function () {
                t.assertResumesAtGoodEvent(
                    kFixedPipeline,
                    {...options, [tokenOption]: errorEvent._id},
                    goodEvent,
                );
            });
        }
    }
});

// Through mongos only: a stage after kKeepOnRouter runs on the router.
const describeOnRouter = FixtureHelpers.isMongos(testDB) ? describe : describe.skip;

describeOnRouter("Resuming a change stream from an error event built on the router", function () {
    const t = setUpStreams();
    const failingOnRouter = [kKeepOnRouter, ...kFailingPipeline];

    it("skips the event, whether or not it fails again", function () {
        const {errorEvent, goodEvent} = t.setUpErrorEvent(failingOnRouter);
        for (const pipeline of [failingOnRouter, kFixedPipeline]) {
            t.assertResumesAtGoodEvent(
                pipeline,
                {...kErrorsAsEventsOptIn, resumeAfter: errorEvent._id},
                goodEvent,
            );
        }
    });
});
