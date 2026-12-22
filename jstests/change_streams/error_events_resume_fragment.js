/**
 * Tests that an opted-in stream resumed from a fragment of a split event fails with
 * ChangeStreamFatalError if that event then fails, because the only token available for the
 * failure is the unsplit event's, which sorts before the requested fragment.
 *
 * Not run against a sharded cluster: there the failing stage runs on a shard, which fails the
 * stream with the original error rather than with ChangeStreamFatalError.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   requires_fcv_91,
 *   assumes_unsharded_collection,
 *   assumes_against_mongod_not_mongos,
 *   do_not_wrap_aggregations_in_facets,
 *   uses_change_streams,
 *   requires_replication,
 * ]
 */
import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    ChangeStreamTest,
    kFailingUserStagePipelines,
    kLargeStringSize,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";

skipTestIfErrorsAsEventsDisabled(db);

const testDB = db.getSiblingDB(jsTestName());
const collName = "test";
const kSplit = {$changeStreamSplitLargeEvent: {}};

describe("Resuming an opted-in change stream from a fragment of a split event", function () {
    let coll;
    let fragment;
    let cst;

    // Opens a stream with an empty first batch, so that every result is read with a getMore.
    function open(streamCst, pipeline, options) {
        return streamCst.startWatchingChanges({
            pipeline: [{$changeStream: options}, ...pipeline],
            collection: coll,
            aggregateOptions: {cursor: {batchSize: 0}},
        });
    }

    before(function () {
        coll = assertDropAndRecreateCollection(testDB, collName);
        assert.commandWorked(coll.insert({_id: 1, a: "x"}));
        const referenceCst = new ChangeStreamTest(testDB);
        const reference = open(referenceCst, [kSplit], {fullDocument: "updateLookup"});
        assert.commandWorked(
            coll.update({_id: 1}, {$set: {name: "fails", a: "y".repeat(kLargeStringSize)}}),
        );
        fragment = referenceCst.getOneChange(reference);
        assert.eq(fragment.splitEvent.fragment, 1, fragment);
        referenceCst.cleanUp();
    });

    beforeEach(function () {
        cst = new ChangeStreamTest(testDB);
    });

    afterEach(function () {
        cst.cleanUp();
    });

    after(function () {
        assert.commandWorked(testDB.dropDatabase());
    });

    function watchFromFragment(pipeline) {
        return open(cst, [...pipeline, kSplit], {
            showErrorsAsEvents: true,
            fullDocument: "updateLookup",
            resumeAfter: fragment._id,
        });
    }

    it("returns the next fragment when the event does not fail", function () {
        const cursor = watchFromFragment([{$addFields: {sz: 1}}]);
        assert.eq(cst.getOneChange(cursor).splitEvent.fragment, 2);
    });

    it("is fatal when the event then fails", function () {
        // The event re-evaluated under the resumed pipeline fails, and the stream cannot report a
        // failure for a fragment.
        assert.throwsWithCode(
            () => cst.getOneChange(watchFromFragment(kFailingUserStagePipelines.addFields)),
            ErrorCodes.ChangeStreamFatalError,
        );
    });
});
