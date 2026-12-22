/**
 * Tests that, on a stream opted in with 'showErrorsAsEvents', an event that is too large to deliver
 * is replaced by an error event, that the stream fails if even the error event is too large, and
 * that a stream that is not opted in fails with the original error.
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
import {describe, it} from "jstests/libs/mochalite.js";
import {getChangeStreamMetricFromShardsSum} from "jstests/libs/query/change_stream_metrics_util.js";
import {
    assertUserPipelineErrorEvent,
    kFailingUserStageError,
    kFailingUserStagePipelines,
    kLargeStringSize,
    kErrorsAsEventsOptIn,
    setUpChangeStreamTest,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";

skipTestIfErrorsAsEventsDisabled(db);

const testDB = db.getSiblingDB(jsTestName());
const collName = "test";
const kMaxEventSize = 16 * 1024 * 1024;
// A string _id of this size makes the oversized event's error event too large too. The error event
// holds the document key, which is about the size of the _id, and the resume token, which encodes
// the key in hex and is about twice that, so the error event is about three times the _id and the
// resume token alone about twice. This size is in the middle of the range where the token can
// still be built but the error event is too large.
const kHugeIdSize = Math.floor(kMaxEventSize / 2.5);

describe("An oversized change stream event", function () {
    const t = setUpChangeStreamTest(testDB, collName);

    it("is replaced by an error event, after which the stream continues", function () {
        assert.commandWorked(t.coll.insert({_id: 1, a: "x"}));
        // The reference stream drops the large fields, so it can deliver the oversized event's
        // identity.
        const reference = t.open(
            [{$project: {operationType: 1, ns: 1, documentKey: 1, clusterTime: 1}}],
            {
                fullDocument: "updateLookup",
            },
        );
        const optedIn = t.open([], {...kErrorsAsEventsOptIn, fullDocument: "updateLookup"});
        const control = t.open([], {fullDocument: "updateLookup"});
        assert.commandWorked(
            t.coll.update({_id: 1}, {$set: {a: "y".repeat(kLargeStringSize), name: {}}}),
        );
        assert.commandWorked(t.coll.insert({_id: 2, a: "z", name: {}}));

        const [oversized, laterEvent] = t.cst.getNextChanges(reference, 2);
        assert.eq(oversized.operationType, "update", oversized);

        const failedBeforeOptedIn = getChangeStreamMetricFromShardsSum(testDB, "largeEventsFailed");
        const errorEvent = t.cst.getOneChange(optedIn);
        const failedOptedIn =
            getChangeStreamMetricFromShardsSum(testDB, "largeEventsFailed") - failedBeforeOptedIn;
        assert.eq(errorEvent.operationType, "error", errorEvent);
        assert.eq(errorEvent.error.source, "oversized-event", errorEvent);
        assert.eq(errorEvent.error.codeName, "BSONObjectTooLarge", errorEvent);
        for (const field of ["_id", "clusterTime", "ns", "documentKey"]) {
            assert.eq(errorEvent[field], oversized[field], {field, errorEvent, oversized});
        }
        const next = t.cst.getOneChange(optedIn);
        assert.eq(next.operationType, "insert", next);
        assert.eq(next._id, laterEvent._id, next);

        // A stream that is not opted in fails with the original error.
        const failedBeforeControl = getChangeStreamMetricFromShardsSum(testDB, "largeEventsFailed");
        assert.throwsWithCode(() => t.cst.getOneChange(control), ErrorCodes.BSONObjectTooLarge);
        const failedControl =
            getChangeStreamMetricFromShardsSum(testDB, "largeEventsFailed") - failedBeforeControl;

        // The counter of large events is bumped the same way when the event is replaced by an error
        // event as when it fails the stream.
        assert.gt(failedControl, 0, "Expected the failing stream to count the large event");
        assert.eq(failedOptedIn, failedControl, {failedOptedIn, failedControl});
    });

    it("fails the stream when its error event is too large too", function () {
        const hugeId = "i".repeat(kHugeIdSize);
        const onRouter = FixtureHelpers.isMongos(testDB);
        // An event with the token but without the key is deliverable, so a reference stream shows
        // the size of the token. An error event holds the token and the key. Through mongos, the
        // shard fails to build the event itself, so the sizes cannot be checked.
        const reference = onRouter ? null : t.open([{$project: {documentKey: 0, fullDocument: 0}}]);
        const cursor = t.open([], kErrorsAsEventsOptIn);
        assert.commandWorked(t.coll.insert({_id: hugeId}));
        if (!onRouter) {
            const tokenEvent = t.cst.getOneChange(reference);
            assert.lt(bsonsize(tokenEvent), kMaxEventSize, "The token alone must be deliverable");
            assert.gt(
                bsonsize(tokenEvent) + bsonsize({documentKey: {_id: hugeId}}),
                kMaxEventSize,
                "The error event must be over the maximum size",
            );
        }
        assert.throwsWithCode(() => t.cst.getOneChange(cursor), ErrorCodes.ChangeStreamFatalError);
    });

    it("is still split by $changeStreamSplitLargeEvent after an earlier error event", function () {
        assert.commandWorked(t.coll.insert({_id: 1, a: "x"}));
        const pipeline = [
            ...kFailingUserStagePipelines.addFields,
            {$changeStreamSplitLargeEvent: {}},
        ];
        const options = {fullDocument: "updateLookup"};
        const reference = t.open([], {});
        const optedIn = t.open(pipeline, {...kErrorsAsEventsOptIn, ...options});
        const control = t.open(pipeline, options);

        // The first update fails in the user stage. The full document is looked up when the event
        // is read, so read the error event before writing the second update, which is large and
        // does not fail.
        assert.commandWorked(t.coll.update({_id: 1}, {$set: {name: "fails"}}));
        const failingEvent = t.cst.getOneChange(reference);
        assertUserPipelineErrorEvent(t.cst.getOneChange(optedIn), failingEvent, {
            code: kFailingUserStageError,
        });
        assert.throwsWithCode(() => t.cst.getOneChange(control), kFailingUserStageError);
        assert.commandWorked(
            t.coll.update({_id: 1}, {$set: {name: {}, a: "y".repeat(kLargeStringSize)}}),
        );

        // The large event is delivered in fragments.
        const [first, second] = t.cst.getNextChanges(optedIn, 2);
        assert.eq(first.splitEvent.fragment, 1, first);
        assert.gt(first.splitEvent.of, 1, first);
        assert.eq(second.splitEvent.fragment, 2, second);
    });
});
