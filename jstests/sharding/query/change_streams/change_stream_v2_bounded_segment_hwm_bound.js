/**
 * Tests that a v2 change stream in ignoreRemovedShards mode advances its client-visible
 * post-batch resume token from shard promises while reading unbounded segments, including when all
 * shards are idle and only their periodic no-op writers move their oplog clocks forward. Bounded
 * segments created by removing a shard are covered in
 * change_stream_v2_bounded_segment_removed_shard.js.
 *
 * @tags: [
 *   assumes_balancer_off,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   requires_fcv_91,
 *   requires_sharding,
 *   uses_change_streams,
 *   config_shard_incompatible,
 *   does_not_support_stepdowns,
 *   incompatible_aubsan,
 *   tsan_incompatible,
 *   resource_intensive,
 * ]
 */

import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    advanceClusterTime,
    ChangeStreamTest,
    withBalancerEnabled,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

const kStage = {ignoreRemovedShards: true};

describe("$changeStream v2 ignoreRemovedShards unbounded segment high water mark", function () {
    let st;
    let db;
    let coll;
    let cst;
    let skipCheckingIndexesWas;

    before(function () {
        skipCheckingIndexesWas = TestData.skipCheckingIndexesConsistentAcrossCluster;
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
            db.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
        );
    });

    after(function () {
        st.stop();
        TestData.skipCheckingIndexesConsistentAcrossCluster = skipCheckingIndexesWas;
    });

    beforeEach(function () {
        coll.drop();
        assert.commandWorked(db.adminCommand({shardCollection: coll.getFullName(), key: {_id: 1}}));
        assert.commandWorked(db.adminCommand({split: coll.getFullName(), middle: {_id: 0}}));
        assert.commandWorked(
            db.adminCommand({
                moveChunk: coll.getFullName(),
                find: {_id: 1},
                to: st.shard1.shardName,
            }),
        );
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

    // Returns a time that every oplog in the fixture has reached, so a stream opened at that time
    // neither stalls on a lagging shard nor skips events written with an earlier cluster time.
    function currentClusterTime() {
        return advanceClusterTime(db, true).clusterTime;
    }

    // Creates an unbounded segment with a gap of several no-op timestamps before a placement
    // change. No user events are written in the gap.
    function makeIdleUnboundedSegment() {
        const startAtOperationTime = currentClusterTime();
        for (let i = 0; i < 3; i++) {
            advanceClusterTime(db, true);
        }
        withBalancerEnabled(st.s, () => {
            assert.commandWorked(
                db.adminCommand({
                    moveChunk: coll.getFullName(),
                    find: {_id: -1},
                    to: st.shard1.shardName,
                }),
            );
        });
        return startAtOperationTime;
    }

    it("advances the postBatchResumeToken while an unbounded segment has only idle shards", function () {
        const startAtOperationTime = makeIdleUnboundedSegment();
        let cursor = openStream({startAtOperationTime});

        cursor = cst.assertNoChange(cursor);
        let previous = cursor.postBatchResumeToken;
        assert(previous, "Expected a postBatchResumeToken", {cursor});

        let advanced = false;
        assert.soon(() => {
            cursor = cst.assertNoChange(cursor);
            if (bsonWoCompare(cursor.postBatchResumeToken, previous) > 0) {
                previous = cursor.postBatchResumeToken;
                advanced = true;
                return true;
            }
            return false;
        }, "postBatchResumeToken did not advance while shards were idle in an unbounded segment");
        assert(advanced);
    });

    it("emits every event exactly once across a placement change", function () {
        const startAtOperationTime = currentClusterTime();
        for (const _id of [1, 2, 3]) {
            assert.commandWorked(coll.insert({_id}));
        }
        withBalancerEnabled(st.s, () => {
            assert.commandWorked(
                db.adminCommand({
                    moveChunk: coll.getFullName(),
                    find: {_id: -1},
                    to: st.shard1.shardName,
                }),
            );
        });
        for (const _id of [4, 5]) {
            assert.commandWorked(coll.insert({_id}));
        }

        const cursor = openStream({startAtOperationTime});
        const events = cst.getNextChanges(cursor, 5);
        assert.eq(
            [1, 2, 3, 4, 5],
            events.map((e) => e.documentKey._id),
        );
        assert.eq(new Set(events.map((e) => tojson(e._id))).size, events.length);
    });

    it("resumes from a token captured inside an unbounded segment", function () {
        const startAtOperationTime = currentClusterTime();
        for (const _id of [1, 2]) {
            assert.commandWorked(coll.insert({_id}));
        }
        withBalancerEnabled(st.s, () => {
            assert.commandWorked(
                db.adminCommand({
                    moveChunk: coll.getFullName(),
                    find: {_id: -1},
                    to: st.shard1.shardName,
                }),
            );
        });
        for (const _id of [3, 4]) {
            assert.commandWorked(coll.insert({_id}));
        }

        const cursor = openStream({startAtOperationTime});
        const [first] = cst.getNextChanges(cursor, 1);
        const midSegmentToken = first._id;
        assert(midSegmentToken, "Expected a resume token from the first change", {first});

        const resumed = openStream({resumeAfter: midSegmentToken});
        const events = cst.getNextChanges(resumed, 3);
        assert.eq(
            [2, 3, 4],
            events.map((e) => e.documentKey._id),
        );
        assert.gte(bsonWoCompare(events[0]._id, first._id), 0);
    });

    it("keeps the postBatchResumeToken monotonic across repeated placement changes", function () {
        const startAtOperationTime = currentClusterTime();
        let cursor = openStream({startAtOperationTime});
        cursor = cst.assertNoChange(cursor);
        let previous = cursor.postBatchResumeToken;

        const targets = [st.shard1.shardName, st.shard0.shardName, st.shard1.shardName];
        for (const target of targets) {
            for (let i = 0; i < 3; i++) {
                advanceClusterTime(db, true);
            }
            withBalancerEnabled(st.s, () => {
                assert.commandWorked(
                    db.adminCommand({
                        moveChunk: coll.getFullName(),
                        find: {_id: -1},
                        to: target,
                    }),
                );
            });
            assert.soon(() => {
                cursor = cst.assertNoChange(cursor);
                return bsonWoCompare(cursor.postBatchResumeToken, previous) > 0;
            }, "postBatchResumeToken did not advance across a new unbounded segment");
            previous = cursor.postBatchResumeToken;
        }
    });
});
