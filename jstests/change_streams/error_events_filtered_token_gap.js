/**
 * Tests that, on a stream opted in with 'showErrorsAsEvents', resuming from a token whose event the
 * resumed stream hides returns a filtered-token gap (an error event) instead of failing, and that a
 * stream that is not opted in fails.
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
import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {afterEach, after, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    assertResumeGapEvent,
    assertUserPipelineErrorEvent,
    ChangeStreamTest,
    collectUntil,
    kFailingUserStageError,
    kFailingUserStagePipelines,
    kKeepOnRouter,
    kErrorsAsEventsOptIn,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";

skipTestIfErrorsAsEventsDisabled(db);

const testDB = db.getSiblingDB(jsTestName());
const collName = "test";
const kGapCodeName = "ChangeStreamResumedTokenFilteredOut";
// Hides the event of document 1.
const kHideFirstDoc = {$match: {"fullDocument._id": {$gt: 1}}};

describe("Resuming a change stream from a token whose event it hides", function () {
    let coll;
    let cst;

    beforeEach(function () {
        coll = assertDropAndRecreateCollection(testDB, collName);
        cst = new ChangeStreamTest(testDB);
    });

    afterEach(function () {
        cst.cleanUp();
    });

    after(function () {
        assert.commandWorked(testDB.dropDatabase());
    });

    function openStream(spec, extraStages = [], aggregateOptions = {cursor: {batchSize: 0}}) {
        return cst.startWatchingChanges({
            pipeline: [{$changeStream: spec}, ...extraStages],
            collection: coll,
            aggregateOptions,
        });
    }

    // Inserts 'docs' and returns their events, read from an unfiltered stream.
    function writeDocs(docs) {
        const reference = openStream({});
        for (const doc of docs) {
            assert.commandWorked(coll.insert(doc));
        }
        // A collection which is sharded implicitly reports other events (e.g. createIndexes) too, and
        // events written in a transaction carry its session, so the inserts are matched by key.
        const events = [];
        collectUntil(cst, reference, (event) => {
            if (event.operationType === "insert") {
                events.push(event);
            }
            return events.length === docs.length;
        });
        assert.eq(
            events.map((event) => event.documentKey._id),
            docs.map((doc) => doc._id),
        );
        return events;
    }

    function writeTwoDocs(name1 = {}, name2 = {}) {
        return writeDocs([
            {_id: 1, name: name1},
            {_id: 2, name: name2},
        ]);
    }

    // Asserts the gap for 'tokenEvent', which ends at 'followingEvent', then returns the gap.
    function assertGap(cursor, tokenEvent, followingEvent) {
        const gap = cst.getOneChange(cursor);
        assertResumeGapEvent(gap, {
            codeName: kGapCodeName,
            token: tokenEvent._id,
            from: tokenEvent.clusterTime,
            to: followingEvent.clusterTime,
        });
        return gap;
    }

    // Asserts the gap for 'tokenEvent', followed by 'followingEvent'.
    function assertGapFollowedByEvent(cursor, tokenEvent, followingEvent) {
        const gap = assertGap(cursor, tokenEvent, followingEvent);
        const next = cst.getOneChange(cursor);
        assert.eq(next._id, followingEvent._id, next);
        return gap;
    }

    // Returns the batch which holds the next result of the stream, with its post-batch token.
    function nextBatchWithResults(cursor) {
        assert.soon(() => cst.getNextBatch(cursor).nextBatch.length > 0);
        return cursor;
    }

    it("returns one gap, then the next event, when the token is hidden by a user $match", function () {
        const [event1, event2] = writeTwoDocs();
        const cursor = openStream({...kErrorsAsEventsOptIn, resumeAfter: event1._id}, [
            kHideFirstDoc,
        ]);
        const gap = assertGapFollowedByEvent(cursor, event1, event2);
        if (FixtureHelpers.isMongos(testDB)) {
            // The gap is built on the router, so it is not attributed to a shard.
            assert(!gap.error.hasOwnProperty("shardId"), "Expected no shardId", {gap});
        }
        // Only one gap: nothing else is pending.
        cst.assertNoChange(cursor);
    });

    it("returns one gap when the token is hidden by the classic-operation filter", function () {
        // The 'create' event is only visible with showExpandedEvents.
        const reference = cst.startWatchingChanges({
            pipeline: [{$changeStream: {showExpandedEvents: true}}],
            collection: 1,
            aggregateOptions: {cursor: {batchSize: 0}},
        });
        assert.commandWorked(testDB.createCollection("created"));
        assert.commandWorked(testDB.created.insert({_id: 1}));
        // Collections which are sharded implicitly report more events (e.g. createIndexes) between
        // the two.
        const [createEvent, ...rest] = collectUntil(
            cst,
            reference,
            (event) => event.operationType === "insert" && event.ns.coll === "created",
        );
        assert.eq(createEvent.operationType, "create", createEvent);
        const createdInsert = rest[rest.length - 1];

        const cursor = cst.startWatchingChanges({
            pipeline: [{$changeStream: {...kErrorsAsEventsOptIn, resumeAfter: createEvent._id}}],
            collection: 1,
            aggregateOptions: {cursor: {batchSize: 0}},
        });
        assertGapFollowedByEvent(cursor, createEvent, createdInsert);
    });

    it("returns the same gap when resumed from the gap's _id", function () {
        const [event1, event2] = writeTwoDocs();
        const first = openStream({...kErrorsAsEventsOptIn, resumeAfter: event1._id}, [
            kHideFirstDoc,
        ]);
        const gap = assertGapFollowedByEvent(first, event1, event2);

        const second = openStream({...kErrorsAsEventsOptIn, resumeAfter: gap._id}, [kHideFirstDoc]);
        const sameGap = assertGapFollowedByEvent(second, event1, event2);
        assert.eq(sameGap, gap);
    });

    it("returns the gap, then an error event when the next event fails", function () {
        const [event1, event2] = writeTwoDocs({}, "fails");
        const stages = [kHideFirstDoc, ...kFailingUserStagePipelines.addFields];
        const cursor = openStream({...kErrorsAsEventsOptIn, resumeAfter: event1._id}, stages);
        assertGap(cursor, event1, event2);
        assertUserPipelineErrorEvent(cst.getOneChange(cursor), event2, {
            code: kFailingUserStageError,
        });
    });

    it("returns the gap past a user $match which stays above the resume check", function () {
        const [event1, event2] = writeTwoDocs();
        // The optimization barrier keeps the $match above the resume check: the resume check
        // otherwise lets a $match (and the $addFields its predicate depends on) swap below it.
        // A user $match never filters error events, so the gap is returned whether or not it
        // stays above the resume check.
        const cursor = openStream({...kErrorsAsEventsOptIn, resumeAfter: event1._id}, [
            kHideFirstDoc,
            kKeepOnRouter,
        ]);
        assertGapFollowedByEvent(cursor, event1, event2);
    });

    it("does not advance the post-batch resume token past the event behind the gap", function () {
        const [event1, event2] = writeTwoDocs();
        const spec = {...kErrorsAsEventsOptIn, resumeAfter: event1._id};
        const cursor = openStream(spec, [kHideFirstDoc]);

        // Return the gap alone in a batch.
        const batch = nextBatchWithResults(cursor);
        assert.eq(batch.nextBatch.length, 1, batch);
        const gap = batch.nextBatch[0];
        assert.eq(gap.operationType, "error", gap);
        assert.eq(batch.postBatchResumeToken, gap._id, batch);

        // Resuming from the post-batch resume token still delivers the event behind the gap.
        const resumed = openStream(
            {...kErrorsAsEventsOptIn, resumeAfter: batch.postBatchResumeToken},
            [kHideFirstDoc],
        );
        assertGapFollowedByEvent(resumed, event1, event2);
    });

    it("reports the gap's token for a batch of only the gap, and never goes backwards", function () {
        const [event1, event2, event3] = writeDocs([{_id: 1}, {_id: 2}, {_id: 3}]);
        const spec = {...kErrorsAsEventsOptIn, resumeAfter: event1._id};
        const cursor = openStream(spec, [kHideFirstDoc]);

        // The gap is reported at the client's token: not at the token of the event behind it.
        const gapBatch = nextBatchWithResults(cursor);
        assert.eq(gapBatch.nextBatch.length, 1, gapBatch);
        assert.eq(gapBatch.nextBatch[0].operationType, "error", gapBatch);
        assert.eq(gapBatch.postBatchResumeToken, event1._id, gapBatch);
        assert.eq(gapBatch.postBatchResumeToken, gapBatch.nextBatch[0]._id, gapBatch);

        // Once the event behind the gap is returned, the token is no earlier than that event's, and
        // never reaches an event which has not been returned yet. It never goes backwards.
        let previous = gapBatch.postBatchResumeToken;
        const events = [event2, event3];
        events.forEach((event, i) => {
            const batch = nextBatchWithResults(cursor);
            assert.eq(batch.nextBatch.length, 1, batch);
            assert.eq(batch.nextBatch[0]._id, event._id, batch);
            const token = batch.postBatchResumeToken;
            assert.gte(bsonWoCompare(token, event._id), 0, {token, event});
            if (i + 1 < events.length) {
                assert.lt(bsonWoCompare(token, events[i + 1]._id), 0, {token, next: events[i + 1]});
            }
            assert.gte(bsonWoCompare(token, previous), 0, {previous, batch});
            previous = token;
        });
    });

    it("fails a stream that is not opted in", function () {
        const [event1] = writeTwoDocs();
        // The stream always fails with 'ChangeStreamFatalError'. It fails at establishment or, when
        // a noop has advanced the high water mark past the hidden token by the time it runs, at the
        // first getMore.
        const res = testDB.runCommand({
            aggregate: collName,
            pipeline: [{$changeStream: {resumeAfter: event1._id}}, kHideFirstDoc],
            cursor: {batchSize: 0},
        });
        if (!res.ok) {
            assert.commandFailedWithCode(res, ErrorCodes.ChangeStreamFatalError);
            return;
        }
        assert.soon(() => {
            const getMoreRes = testDB.runCommand({getMore: res.cursor.id, collection: collName});
            if (getMoreRes.ok) {
                // The event which surpassed the hidden token fails the stream on the next pull.
                return false;
            }
            assert.commandFailedWithCode(getMoreRes, ErrorCodes.ChangeStreamFatalError);
            return true;
        });
    });
});
