/**
 * Tests that a v2 change stream in ignoreRemovedShards mode reads correctly through a bounded
 * segment. The segment is bounded by draining and removing a shard that was part of the
 * collection's historical placement while leaving a survivor shard in the cluster.
 *
 * @tags: [
 *   assumes_balancer_off,
 *   config_shard_incompatible,
 *   does_not_support_stepdowns,
 *   do_not_run_in_whole_cluster_passthrough,
 *   do_not_run_in_whole_db_passthrough,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   incompatible_aubsan,
 *   requires_fcv_91,
 *   requires_sharding,
 *   resource_intensive,
 *   tsan_incompatible,
 *   uses_change_streams,
 * ]
 */
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    readShardTargetingDelta,
    ServerStatusMetrics,
} from "jstests/libs/query/change_stream_metrics_util.js";
import {
    advanceClusterTime,
    ChangeStreamTest,
    getNextClusterTime,
    withBalancerEnabled,
    waitForClusterTime,
} from "jstests/libs/query/change_stream_util.js";
import {removeShard} from "jstests/sharding/libs/remove_shard_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

const kStage = {version: "v2", ignoreRemovedShards: true};

describe("$changeStream v2 bounded segment with a removed shard", function () {
    let st;
    let db;
    let coll;
    let cst;
    let previousSkip;
    let startTime;
    let promiseStartTime;
    let segmentEnd;

    before(function () {
        previousSkip = TestData.skipCheckingIndexesConsistentAcrossCluster;
        TestData.skipCheckingIndexesConsistentAcrossCluster = true;

        st = new ShardingTest({
            shards: 2,
            mongos: 1,
            config: 1,
            rs: {
                nodes: 1,
                setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
            },
            other: {enableBalancer: false},
        });
        db = st.s.getDB(jsTestName());
        coll = db.test;
        assert.commandWorked(
            db.adminCommand({
                enableSharding: db.getName(),
                primaryShard: st.shard0.shardName,
            }),
        );
        assert.commandWorked(db.adminCommand({shardCollection: coll.getFullName(), key: {_id: 1}}));
        assert.commandWorked(db.adminCommand({split: coll.getFullName(), middle: {_id: 0}}));
        assert.commandWorked(
            db.adminCommand({
                moveChunk: coll.getFullName(),
                find: {_id: 1},
                to: st.shard1.shardName,
            }),
        );

        startTime = waitForClusterTime(db, st);
        assert.commandWorked(coll.insert({_id: 1}));
        const referenceCst = new ChangeStreamTest(db);
        const referenceCursor = referenceCst.startWatchingChanges({
            pipeline: [{$changeStream: {...kStage, startAtOperationTime: startTime}}],
            collection: coll,
            aggregateOptions: {cursor: {batchSize: 0}},
        });
        const [firstEvent] = referenceCst.getNextChanges(referenceCursor, 1);
        referenceCst.cleanUp();
        promiseStartTime = getNextClusterTime(decodeResumeToken(firstEvent._id).clusterTime);
        advanceClusterTime(db, true);
        advanceClusterTime(db, true);

        withBalancerEnabled(st.s, () => {
            assert.commandWorked(
                db.adminCommand({
                    moveChunk: coll.getFullName(),
                    find: {_id: -1},
                    to: st.shard1.shardName,
                    _waitForDelete: true,
                }),
            );
            assert.commandWorked(
                db.adminCommand({movePrimary: db.getName(), to: st.shard1.shardName}),
            );
            removeShard(st, st.shard0.shardName);
        });

        const placement = assert.commandWorked(
            st.configRS.getPrimary().adminCommand({
                _configsvrGetHistoricalPlacement: coll.getFullName(),
                at: startTime,
                ignoreRemovedShards: true,
                checkIfPointInTimeIsInFuture: false,
            }),
        ).historicalPlacement;
        assert.eq(true, placement.anyRemovedShardDetected, {placement});
        assert(placement.nextPlacementChangedAt, "expected a bounded segment", {placement});
        segmentEnd = placement.nextPlacementChangedAt;
        assert.gt(timestampCmp(segmentEnd, promiseStartTime), 0, {
            segmentEnd,
            promiseStartTime,
        });

        assert.commandWorked(coll.insert({_id: 2}));
        assert.commandWorked(coll.insert({_id: 3}));
    });

    after(function () {
        st.stop();
        TestData.skipCheckingIndexesConsistentAcrossCluster = previousSkip;
    });

    beforeEach(function () {
        cst = new ChangeStreamTest(db);
    });

    afterEach(function () {
        cst.cleanUp();
    });

    function openStream(spec) {
        return cst.startWatchingChanges({
            pipeline: [{$changeStream: {...kStage, ...spec}}],
            collection: coll,
            aggregateOptions: {cursor: {batchSize: 0}},
        });
    }

    it("delivers every event exactly once across the bounded segment boundary", function () {
        let events;
        const delta = ServerStatusMetrics.withServerStatusMetrics(db, () => {
            const cursor = openStream({startAtOperationTime: startTime});
            events = cst.getNextChanges(cursor, 3);
        });
        const metrics = readShardTargetingDelta(delta);
        assert.gte(metrics.topologyState.fetchingDegradedGettingChangeEvent, 1, {metrics});
        assert.eq(
            [1, 2, 3],
            events.map((event) => event.documentKey._id),
        );
        assert.eq(new Set(events.map((event) => tojson(event._id))).size, events.length);
        assert.lt(timestampCmp(decodeResumeToken(events[0]._id).clusterTime, segmentEnd), 0, {
            token: events[0]._id,
            segmentEnd,
        });
        assert.gt(timestampCmp(decodeResumeToken(events[2]._id).clusterTime, segmentEnd), 0, {
            token: events[2]._id,
            segmentEnd,
        });
    });

    it("resumes from a token captured inside the bounded segment", function () {
        const cursor = openStream({startAtOperationTime: startTime});
        const [first] = cst.getNextChanges(cursor, 1);
        assert.eq(1, first.documentKey._id);
        assert.lt(timestampCmp(decodeResumeToken(first._id).clusterTime, segmentEnd), 0, {
            token: first._id,
            segmentEnd,
        });

        const resumed = openStream({resumeAfter: first._id});
        const events = cst.getNextChanges(resumed, 2);
        assert.eq(
            [2, 3],
            events.map((event) => event.documentKey._id),
        );
        assert.gte(bsonWoCompare(events[0]._id, first._id), 0);
    });

    it("keeps the postBatchResumeToken monotonic across the bounded segment boundary", function () {
        const cursor = openStream({startAtOperationTime: startTime});
        const events = cst.getNextChanges(cursor, 3);
        assert.eq(
            [1, 2, 3],
            events.map((event) => event.documentKey._id),
        );

        // Events from different shards can share a cluster time, so only require that cluster
        // times do not regress.
        let previous = decodeResumeToken(events[0]._id).clusterTime;
        for (const event of events.slice(1)) {
            const current = decodeResumeToken(event._id).clusterTime;
            assert.gte(timestampCmp(current, previous), 0, {current, previous});
            previous = current;
        }
        const pbrt = cursor.postBatchResumeToken;
        assert(pbrt, "expected a postBatchResumeToken");
        assert.gte(timestampCmp(decodeResumeToken(pbrt).clusterTime, previous), 0, {
            pbrt,
            previous,
        });
        assert.gte(timestampCmp(decodeResumeToken(pbrt).clusterTime, segmentEnd), 0, {
            pbrt,
            segmentEnd,
        });
    });
});
