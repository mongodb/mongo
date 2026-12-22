/**
 * Tests that, through mongos, a failing user stage on an opted-in stream returns error events and
 * ordinary events in merge order when the failures happen on both shards.
 *
 * The router-side user stage cases run through mongos in the passthrough suite, in
 * error_events_user_stage_router.js.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   requires_fcv_91,
 *   requires_sharding,
 *   uses_change_streams,
 *   do_not_wrap_aggregations_in_facets,
 * ]
 */
import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    assertUserPipelineErrorEvent,
    ChangeStreamTest,
    failOnOperationType,
    kFailingUserStageError as kFailureCode,
    kFailingUserStagePipelines,
    kFailingName,
    kGoodName,
    kErrorsAsEventsOptIn,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

describe("A failing user stage on a change stream across two shards", function () {
    let st;
    let mongosDB;
    let coll;
    let cst;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            mongos: 1,
            rs: {nodes: 1, setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1}},
            other: {enableBalancer: false},
        });
        skipTestIfErrorsAsEventsDisabled(st.s, () => st.stop());
        mongosDB = st.s.getDB(jsTestName());
        assert.commandWorked(
            mongosDB.adminCommand({
                enableSharding: mongosDB.getName(),
                primaryShard: st.shard0.shardName,
            }),
        );
    });

    beforeEach(function () {
        // Shards the test collection with one chunk per shard: _id < 0 on shard0, _id >= 0 on
        // shard1.
        coll = assertDropAndRecreateCollection(mongosDB, "test");
        assert.commandWorked(
            mongosDB.adminCommand({shardCollection: coll.getFullName(), key: {_id: 1}}),
        );
        assert.commandWorked(mongosDB.adminCommand({split: coll.getFullName(), middle: {_id: 0}}));
        assert.commandWorked(
            mongosDB.adminCommand({
                moveChunk: coll.getFullName(),
                find: {_id: 1},
                to: st.shard1.shardName,
            }),
        );
        cst = new ChangeStreamTest(mongosDB);
    });

    afterEach(function () {
        cst.cleanUp();
    });

    after(function () {
        st.stop();
    });

    // Opens a stream with an empty first batch, so that every result is read with a getMore.
    function open(pipeline, options = {}) {
        return cst.startWatchingChanges({
            pipeline: [{$changeStream: options}, ...pipeline],
            collection: coll,
            aggregateOptions: {cursor: {batchSize: 0}},
        });
    }

    it("returns error events and inserts in merge order", function () {
        const reference = open([]);
        const optedIn = open(kFailingUserStagePipelines.addFields, kErrorsAsEventsOptIn);

        // Alternate between the shards; the failing documents are on both.
        const names = [kFailingName, kGoodName, kGoodName, kFailingName, kFailingName, kGoodName];
        names.forEach((name, i) => {
            const id = i < 3 ? -(i + 1) : i - 2;
            assert.commandWorked(coll.insert({_id: id, name}));
        });

        const referenceEvents = cst.getNextChanges(reference, names.length);
        const actual = cst.getNextChanges(optedIn, names.length);

        // Events are delivered in merge order, which interleaves the shards and is not the
        // insertion order: pair every actual event with the reference event of the same token.
        const referenceByToken = new Map(referenceEvents.map((event) => [event._id._data, event]));
        actual.forEach((event) => {
            const referenceEvent = referenceByToken.get(event._id._data);
            assert(referenceEvent, event);
            if (referenceEvent.fullDocument.name === kFailingName) {
                assertUserPipelineErrorEvent(event, referenceEvent, {code: kFailureCode});
            } else {
                assert.eq(event.operationType, "insert", event);
                assert.eq(event._id, referenceEvent._id, event);
            }
        });
    });

    // Failures on the DDL and control events of a whole-database stream, which have no document key.
    for (const operationType of ["shardCollection", "migrateLastChunkFromShard"]) {
        it(`returns an error event for a failing ${operationType} event, and the stream continues`, function () {
            mongosDB.getCollection("ddl").drop();
            const options = {showExpandedEvents: true, showSystemEvents: true};
            const failingPipeline = failOnOperationType(operationType);
            const openOnDb = (pipeline, extraOptions) =>
                cst.startWatchingChanges({
                    pipeline: [{$changeStream: {...options, ...extraOptions}}, ...pipeline],
                    collection: 1,
                    aggregateOptions: {cursor: {batchSize: 0}},
                });
            const reference = openOnDb([], {});
            const optedIn = openOnDb(failingPipeline, kErrorsAsEventsOptIn);
            const control = openOnDb(failingPipeline, {});

            // Creates a collection, shards it, which leaves its only chunk on the primary shard, and
            // moves that chunk, which is the last one of the shard, to the other shard.
            const ddlColl = mongosDB.getCollection("ddl");
            assert.commandWorked(mongosDB.createCollection(ddlColl.getName()));
            assert.commandWorked(
                mongosDB.adminCommand({shardCollection: ddlColl.getFullName(), key: {_id: 1}}),
            );
            assert.commandWorked(ddlColl.insert({_id: 1}));
            assert.commandWorked(
                mongosDB.adminCommand({
                    moveChunk: ddlColl.getFullName(),
                    find: {_id: 1},
                    to: st.shard1.shardName,
                    _waitForDelete: true,
                }),
            );
            assert.commandWorked(ddlColl.insert({_id: 2}));

            const kNumEvents = 6;
            const referenceEvents = cst.getNextChanges(reference, kNumEvents);
            const actual = cst.getNextChanges(optedIn, kNumEvents);
            assert(
                referenceEvents.some((event) => event.operationType === operationType),
                referenceEvents,
            );

            // The error event replaces the event with its token, and no other event changes.
            const referenceByToken = new Map(
                referenceEvents.map((event) => [event._id._data, event]),
            );
            let numErrorEvents = 0;
            actual.forEach((event) => {
                const referenceEvent = referenceByToken.get(event._id._data);
                assert(referenceEvent, event);
                if (referenceEvent.operationType === operationType) {
                    assertUserPipelineErrorEvent(event, referenceEvent, {code: kFailureCode});
                    assert(!event.hasOwnProperty("documentKey"), event);
                    ++numErrorEvents;
                } else {
                    assert.eq(event.operationType, referenceEvent.operationType, event);
                }
            });
            assert.eq(numErrorEvents, 1, actual);

            // A stream that is not opted in fails with the original error.
            assert.throwsWithCode(() => cst.getNextChanges(control, kNumEvents), kFailureCode);
        });
    }
});
