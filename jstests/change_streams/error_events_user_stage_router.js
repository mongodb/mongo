/**
 * Tests that, through mongos, a user stage which fails on the router produces an error event with no
 * shardId, that an error event built on a shard is not changed by the router's stages, and that a
 * stream which is not opted in closes. A stage after kKeepOnRouter runs on the router. The same
 * failures on the shards are in error_events_user_stage.js.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   requires_fcv_91,
 *   assumes_unsharded_collection,
 *   do_not_wrap_aggregations_in_facets,
 *   uses_change_streams,
 *   requires_replication,
 * ]
 */
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {describe, it} from "jstests/libs/mochalite.js";
import {
    assertUserPipelineErrorEvent,
    kFailingName,
    kFailingUserStageError as kFailureCode,
    kFailingUserStagePipelines,
    kGoodName,
    kKeepOnRouter,
    kErrorsAsEventsOptIn,
    setUpChangeStreamTest,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";

skipTestIfErrorsAsEventsDisabled(db);

const testDB = db.getSiblingDB(jsTestName());
const collName = "test";
const kFailing = kFailingUserStagePipelines.addFields;

const describeOnRouter = FixtureHelpers.isMongos(testDB) ? describe : describe.skip;

describeOnRouter("A failing user stage on a change stream through a router", function () {
    const t = setUpChangeStreamTest(testDB, collName);

    it("returns an error event with no shardId when the stage runs on the router", function () {
        const reference = t.open([]);
        const pipeline = [kKeepOnRouter, ...kFailing, {$addFields: {routerMarker: 1}}];
        const optedIn = t.open(pipeline, kErrorsAsEventsOptIn);
        t.insertDocs([kFailingName, kGoodName]);
        const [failingEvent, goodEvent] = t.cst.getNextChanges(reference, 2);
        const errorEvent = t.cst.getOneChange(optedIn);
        assertUserPipelineErrorEvent(errorEvent, failingEvent, {
            code: kFailureCode,
            expectNoShardId: true,
        });
        // The error event is not passed to the router stage after the failing one.
        assert(!errorEvent.hasOwnProperty("routerMarker"), "Unexpected routerMarker", {errorEvent});
        const next = t.cst.getOneChange(optedIn);
        assert.eq(next._id, goodEvent._id, next);
        assert.eq(next.routerMarker, 1, next);
    });

    it("returns a shard's error event unchanged by the router's stages", function () {
        const reference = t.open([]);
        const pipeline = [
            ...kFailing,
            kKeepOnRouter,
            {$addFields: {routerMarker: 1}},
            {$match: {operationType: {$ne: "error"}}},
        ];
        const optedIn = t.open(pipeline, kErrorsAsEventsOptIn);
        t.insertDocs([kFailingName, kGoodName]);
        const [failingEvent, goodEvent] = t.cst.getNextChanges(reference, 2);
        const errorEvent = t.cst.getOneChange(optedIn);
        assertUserPipelineErrorEvent(errorEvent, failingEvent, {code: kFailureCode});
        assert(!errorEvent.hasOwnProperty("routerMarker"), "Unexpected routerMarker", {errorEvent});
        const next = t.cst.getOneChange(optedIn);
        assert.eq(next._id, goodEvent._id, next);
        assert.eq(next.routerMarker, 1, next);
    });

    it("closes a stream that is not opted in when the stage runs on the router", function () {
        const control = t.open([kKeepOnRouter, ...kFailing]);
        t.insertDocs([kFailingName]);
        assert.throwsWithCode(() => t.cst.getOneChange(control), kFailureCode);
    });
});
