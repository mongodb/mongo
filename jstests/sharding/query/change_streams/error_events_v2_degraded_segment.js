/**
 * Tests that an opted-in v2 'ignoreRemovedShards' stream resumed through a degraded segment, which
 * contains events of a surviving shard, reads on past the end of the segment, and that the same
 * holds for a stream resumed from a token which the filter hides, which returns a gap and then the
 * first event past the segment. The resume check and the topology stage share the results merger's
 * undo mode.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   requires_fcv_91,
 *   requires_sharding,
 *   uses_change_streams,
 *   assumes_balancer_off,
 *   config_shard_incompatible,
 *   # The test removes a shard, which is too slow on the sanitizer build variants.
 *   incompatible_aubsan,
 *   tsan_incompatible,
 *   resource_intensive,
 * ]
 */
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    readShardTargetingDelta,
    ServerStatusMetrics,
} from "jstests/libs/query/change_stream_metrics_util.js";
import {
    ChangeStreamTest,
    withBalancerEnabled,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {removeShard} from "jstests/sharding/libs/remove_shard_util.js";

const kStage = {version: "v2", ignoreRemovedShards: true};

describe("An opted-in v2 change stream resumed through a degraded segment", function () {
    let st;
    let testDB;
    let coll;
    let cst;
    let skipCheckingIndexesWas;
    // The events of {_id: 1} to {_id: 5}, in order. Shard0's event of {_id: -1} is gone with it.
    let events;

    before(function () {
        // The index consistency check fails with a removed shard.
        skipCheckingIndexesWas = TestData.skipCheckingIndexesConsistentAcrossCluster;
        TestData.skipCheckingIndexesConsistentAcrossCluster = true;

        st = new ShardingTest({
            shards: 2,
            mongos: 1,
            config: 1,
            rs: {nodes: 1, setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1}},
            other: {enableBalancer: false},
        });
        skipTestIfErrorsAsEventsDisabled(st.s, () => st.stop());
        testDB = st.s.getDB(jsTestName());
        coll = testDB.test;
        assert.commandWorked(
            testDB.adminCommand({
                enableSharding: testDB.getName(),
                primaryShard: st.shard0.shardName,
            }),
        );
        assert.commandWorked(
            testDB.adminCommand({shardCollection: coll.getFullName(), key: {_id: 1}}),
        );
        assert.commandWorked(testDB.adminCommand({split: coll.getFullName(), middle: {_id: 0}}));
        assert.commandWorked(
            testDB.adminCommand({
                moveChunk: coll.getFullName(),
                find: {_id: 1},
                to: st.shard1.shardName,
            }),
        );

        // Placement during the first segment: shard0 owns {_id < 0}, shard1 owns {_id >= 0}.
        const startAtOperationTime = testDB.runCommand({hello: 1}).operationTime;
        assert.commandWorked(coll.insert({_id: -1}));
        for (const _id of [1, 2, 3]) {
            assert.commandWorked(coll.insert({_id}));
        }

        // Placement changes, which ends the segment, and shard0 goes away.
        withBalancerEnabled(st.s, () => {
            assert.commandWorked(
                testDB.adminCommand({
                    moveChunk: coll.getFullName(),
                    find: {_id: -1},
                    to: st.shard1.shardName,
                }),
            );
            assert.commandWorked(
                testDB.adminCommand({movePrimary: testDB.getName(), to: st.shard1.shardName}),
            );
            removeShard(st, st.shard0.shardName);
        });
        for (const _id of [4, 5]) {
            assert.commandWorked(coll.insert({_id}));
        }

        const readCst = new ChangeStreamTest(testDB);
        const reference = readCst.startWatchingChanges({
            pipeline: [{$changeStream: {...kStage, startAtOperationTime}}],
            collection: coll,
            aggregateOptions: {cursor: {batchSize: 0}},
        });
        events = readCst.getNextChanges(reference, 5);
        readCst.cleanUp();
        assert.eq(
            events.map((e) => e.documentKey._id),
            [1, 2, 3, 4, 5],
        );
    });

    beforeEach(function () {
        cst = new ChangeStreamTest(testDB);
    });

    afterEach(function () {
        cst.cleanUp();
    });

    after(function () {
        st.stop();
        TestData.skipCheckingIndexesConsistentAcrossCluster = skipCheckingIndexesWas;
    });

    // Resumes after the first event and reads 'count' results, asserting that the resumed stream
    // read the first segment in degraded mode.
    function resumeAndRead(extraStages, count) {
        let results;
        const delta = ServerStatusMetrics.withServerStatusMetrics(testDB, () => {
            const cursor = cst.startWatchingChanges({
                pipeline: [
                    {
                        $changeStream: {
                            ...kStage,
                            showErrorsAsEvents: true,
                            resumeAfter: events[0]._id,
                        },
                    },
                    ...extraStages,
                ],
                collection: coll,
                aggregateOptions: {cursor: {batchSize: 0}},
            });
            results = cst.getNextChanges(cursor, count);
        });
        const metrics = readShardTargetingDelta(delta);
        assert.gte(metrics.topologyState.fetchingDegradedGettingChangeEvent, 1, {metrics});
        return results;
    }

    it("reads on past the end of the segment", function () {
        const results = resumeAndRead([], 4);
        assert.eq(
            results.map((e) => e._id),
            events.slice(1).map((e) => e._id),
        );
    });

    it("returns a gap, then the first event past the segment, for a token the filter hides", function () {
        // Every event of the segment is hidden: the first event which survives is past its end.
        const results = resumeAndRead([{$match: {"fullDocument._id": {$gte: 4}}}], 3);
        assert.eq(results[0].operationType, "error", results);
        assert.eq(results[0]._id, events[0]._id, results);
        assert.eq(
            results.slice(1).map((e) => e._id),
            events.slice(3).map((e) => e._id),
        );
    });
});
