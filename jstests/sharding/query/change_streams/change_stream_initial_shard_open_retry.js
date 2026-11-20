/**
 * Tests that a whole-cluster change stream whose initial data shard open fails with 'ShardNotFound'
 * (a shard is removed between the placement fetch and the cursor open) still delivers change events
 * from the stream's own start point after it retries.
 *
 * The fail point 'changeStreamTopologyV2HangBeforeOpeningCursors' pauses the segment after the
 * placement has been fetched but before any cursor is opened, so the shard removal happens in that
 * window deterministically.
 *
 * @tags: [
 *   assumes_balancer_off,
 *   config_shard_incompatible,
 *   does_not_support_stepdowns,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   requires_fcv_90,
 *   requires_sharding,
 *   uses_change_streams,
 *   tsan_incompatible,
 *   incompatible_aubsan,
 * ]
 */
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {describe, it, before, beforeEach, after, afterEach} from "jstests/libs/mochalite.js";
import {withFailPoint} from "jstests/libs/fail_point_util.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {
    distributeCollectionDataOverShards,
    removeShardFromCluster,
    waitForClusterTime,
} from "jstests/libs/query/change_stream_util.js";

// Opens a whole-cluster ignoreRemovedShards change stream at 'ts' in a background shell and waits
// until it delivers the insert of 'markerId'. Returns the parallel-shell handle.
function startWholeClusterStreamAwaitingMarker(port, ts, markerId, comment) {
    return startParallelShell(
        funWithArgs(
            function (ts, markerId, comment) {
                // A whole-cluster change stream must be opened on the 'admin' database with no
                // collection name.
                const streamDb = db.getSiblingDB("admin");
                const res = streamDb.runCommand({
                    aggregate: 1,
                    pipeline: [
                        {
                            $changeStream: {
                                version: "v2",
                                startAtOperationTime: ts,
                                allChangesForCluster: true,
                                ignoreRemovedShards: true,
                            },
                        },
                    ],
                    cursor: {batchSize: 0},
                    comment,
                });
                assert.commandWorked(res);
                const cursorId = res.cursor.id;
                // 'res.cursor.ns' is the full namespace (for example 'admin.$cmd.aggregate');
                // 'getMore' wants only the collection part.
                const collection = res.cursor.ns.substring(res.cursor.ns.indexOf(".") + 1);

                let found = false;
                try {
                    assert.soon(() => {
                        const batch = streamDb.runCommand({
                            getMore: cursorId,
                            collection,
                            batchSize: 100,
                            maxTimeMS: 2000,
                        });
                        assert.commandWorked(batch);
                        // A change event's '_id' is its resume token; the document id is under
                        // 'documentKey'.
                        found = batch.cursor.nextBatch.some(
                            (doc) =>
                                doc.operationType === "insert" &&
                                doc.documentKey &&
                                doc.documentKey._id === markerId,
                        );
                        // Stop once the marker is delivered or the stream is exhausted.
                        return found || batch.cursor.id.toString() === "0";
                    }, "expected the change stream to deliver the marker event");
                    assert(found, "change stream did not deliver the marker event");
                } finally {
                    assert.commandWorked(
                        streamDb.runCommand({killCursors: collection, cursors: [cursorId]}),
                    );
                }
            },
            ts,
            markerId,
            comment,
        ),
        port,
    );
}

// Returns the whole-cluster data shard set that the shard targeter uses at 'atClusterTime'. For a
// whole-cluster change stream this is the union of the placements of every tracked namespace,
// including the primary shard of each database.
function getWholeClusterTargetShards(st, atClusterTime) {
    const res = st.configRS.getPrimary().getDB("admin").runCommand({
        _configsvrGetHistoricalPlacement: "",
        at: atClusterTime,
        targetWholeCluster: true,
        ignoreRemovedShards: true,
        checkIfPointInTimeIsInFuture: false,
    });
    assert.commandWorked(res, "failed to fetch whole-cluster historical placement", {
        atClusterTime,
    });
    return res.historicalPlacement.shards;
}

// Parses a line of the JSON-format server log, returning null if it is not valid JSON.
function tryParseLogLine(line) {
    try {
        return JSON.parse(line);
    } catch (e) {
        return null;
    }
}

describe("whole-cluster change stream initial shard-open retry", () => {
    const dbName = "initial_shard_open_retry";

    let st;
    let db;
    let coll;
    let shardsToReAdd = [];

    before(() => {
        st = new ShardingTest({
            shards: 3,
            mongos: 1,
            config: 1,
            rs: {
                nodes: 1,
                setParameter: {
                    writePeriodicNoops: true,
                    periodicNoopIntervalSecs: 1,
                },
            },
            mongosOptions: {
                setParameter: {
                    logComponentVerbosity: tojson({query: {verbosity: 3}}),
                },
            },
            other: {
                enableBalancer: false,
                configOptions: {
                    setParameter: {
                        writePeriodicNoops: true,
                        periodicNoopIntervalSecs: 1,
                    },
                },
            },
        });
    });

    after(() => {
        st.stop();
    });

    beforeEach(() => {
        shardsToReAdd = [];
        db = st.s.getDB(dbName);
        db.dropDatabase();
        coll = db.test;
    });

    afterEach(() => {
        // Re-add any shard that the test removed, so the cluster is whole again and can be shut
        // down cleanly.
        shardsToReAdd.forEach((shard) => {
            st.restartShardClean(shard);
            assert.commandWorked(
                st.s.adminCommand({
                    addShard: shard.rs.getURL(),
                    name: shard.shardName,
                }),
            );
        });
    });

    it("delivers events from the stream start when one of two data shards is removed", () => {
        assert.commandWorked(
            st.s.adminCommand({
                enableSharding: db.getName(),
                primaryShard: st.shard0.shardName,
            }),
        );
        assert.commandWorked(db.adminCommand({shardCollection: coll.getFullName(), key: {_id: 1}}));
        distributeCollectionDataOverShards(db, coll, {
            middle: {_id: 0},
            chunks: [
                {find: {_id: -1}, to: st.shard0.shardName},
                {find: {_id: 1}, to: st.shard1.shardName},
            ],
        });

        // Capture the start point of the change stream. Both shard0 and shard1 are in the cluster
        // placement at this time.
        const T_before = waitForClusterTime(db, st);

        const markerId = -100;
        const comment = "initial_shard_open_retry_two_shards";

        withFailPoint(st.s, "changeStreamTopologyV2HangBeforeOpeningCursors", (fp) => {
            const awaitStream = startWholeClusterStreamAwaitingMarker(
                st.s.port,
                T_before,
                markerId,
                comment,
            );

            // Wait until the segment is paused between the placement fetch and the cursor open.
            fp.wait();

            // Insert a marker event on shard0 (a surviving shard) after the stream's start
            // point. The stream must deliver it once it has retried the initial open.
            assert.commandWorked(coll.insert({_id: markerId}));

            // Remove shard1 so the initial data shard open fails with 'ShardNotFound'.
            removeShardFromCluster(st, st.shard1.shardName, () => {
                assert.commandWorked(
                    db.adminCommand({
                        moveChunk: coll.getFullName(),
                        find: {_id: 1},
                        to: st.shard2.shardName,
                        _waitForDelete: true,
                    }),
                );
            });
            // Schedule shard1 for re-adding only now that it has actually been removed, so that a
            // failure earlier in this callback cannot make 'afterEach' re-add a shard that is
            // still part of the cluster.
            shardsToReAdd.push(st.shard1);

            fp.off();
            awaitStream();
        });
    });

    it("delivers events from the stream start when the only data shard is removed", () => {
        // Make both the database's primary shard and the collection's only chunk live on shard1.
        // The whole-cluster placement is the union of the database placement (its primary shard) and
        // the collection placement (its chunks); with both on shard1, shard1 is the stream's only
        // data shard, so removing it makes every initial data shard open fail.
        assert.commandWorked(
            st.s.adminCommand({
                enableSharding: db.getName(),
                primaryShard: st.shard1.shardName,
            }),
        );
        assert.commandWorked(db.adminCommand({shardCollection: coll.getFullName(), key: {_id: 1}}));

        const T_before = waitForClusterTime(db, st);

        // Assert that shard1 really is the stream's only data shard. If the database primary were
        // left on another shard (for example shard0), removing shard1 would leave that shard
        // available and the slow path would open it, so the initial open would not fail for every
        // target.
        assert.sameMembers(
            [st.shard1.shardName],
            getWholeClusterTargetShards(st, T_before),
            "expected shard1 to be the stream's only data shard",
        );

        const markerId = -100;
        const comment = "initial_shard_open_retry_one_shard";

        const logOffsetBefore = checkLog.getGlobalLog(st.s).length;

        withFailPoint(st.s, "changeStreamTopologyV2HangBeforeOpeningCursors", (fp) => {
            const awaitStream = startWholeClusterStreamAwaitingMarker(
                st.s.port,
                T_before,
                markerId,
                comment,
            );

            // Wait until the segment is paused between the placement fetch and the cursor open.
            fp.wait();

            // Drain both the database primary and the collection's only chunk off shard1 while the
            // stream is paused, so that shard1 can be removed and every initial data shard open
            // fails with 'ShardNotFound'.
            removeShardFromCluster(st, st.shard1.shardName, () => {
                assert.commandWorked(
                    db.adminCommand({
                        moveChunk: coll.getFullName(),
                        find: {_id: 0},
                        to: st.shard2.shardName,
                        _waitForDelete: true,
                    }),
                );
                assert.commandWorked(
                    st.s.adminCommand({
                        movePrimary: db.getName(),
                        to: st.shard2.shardName,
                    }),
                );
            });
            // Schedule shard1 for re-adding only now that it has actually been removed, so that a
            // failure earlier in this callback cannot make 'afterEach' re-add a shard that is
            // still part of the cluster.
            shardsToReAdd.push(st.shard1);

            fp.off();

            // Insert a marker event on the collection, now on shard2. The stream must deliver
            // it once it has retried the initial open.
            assert.commandWorked(coll.insert({_id: markerId}));
            awaitStream();

            // The initial data shard open must have failed for every target, so no data shard
            // cursor may have been open when the 'ShardNotFound' error was caught.
            const shardNotFoundEntries = checkLog
                .getGlobalLog(st.s)
                .slice(logOffsetBefore)
                .map(tryParseLogLine)
                .filter((entry) => entry !== null && entry.id === 10657542);
            assert.gt(
                shardNotFoundEntries.length,
                0,
                "expected the initial data shard open to fail with 'ShardNotFound'",
            );
            for (const entry of shardNotFoundEntries) {
                assert.eq(
                    [],
                    entry.attr.currentlyTargetedDataShards,
                    "expected no data shard cursor to be open when 'ShardNotFound' was caught",
                    {entry},
                );
            }
        });
    });

    it("delivers events from the stream start when the retry segment is unbounded", () => {
        // An unsharded database has a single placement entry (its primary shard). Removing that
        // shard moves the database primary in a single placement change, so the retried segment
        // start has no pending placement change. The whole-cluster targeter then keeps the config
        // server cursor open instead of closing it (an unbounded segment). The retried initial data
        // shard open must still be treated as the stream's initial data shard set, and the config
        // server cursor must not be opened a second time.
        assert.commandWorked(
            st.s.adminCommand({
                enableSharding: db.getName(),
                primaryShard: st.shard1.shardName,
            }),
        );

        const T_before = waitForClusterTime(db, st);

        assert.sameMembers(
            [st.shard1.shardName],
            getWholeClusterTargetShards(st, T_before),
            "expected shard1 to be the stream's only data shard",
        );

        const markerId = -100;
        const comment = "initial_shard_open_retry_unbounded";
        const logOffsetBefore = checkLog.getGlobalLog(st.s).length;

        withFailPoint(st.s, "changeStreamTopologyV2HangBeforeOpeningCursors", (fp) => {
            const awaitStream = startWholeClusterStreamAwaitingMarker(
                st.s.port,
                T_before,
                markerId,
                comment,
            );

            // Wait until the segment is paused between the placement fetch and the cursor open.
            fp.wait();

            // Move the database primary off shard1 so the whole-cluster placement changes in a
            // single step, then remove shard1. Every initial data shard open now fails with
            // 'ShardNotFound'.
            removeShardFromCluster(st, st.shard1.shardName, () => {
                assert.commandWorked(
                    st.s.adminCommand({movePrimary: db.getName(), to: st.shard2.shardName}),
                );
            });
            // Schedule shard1 for re-adding only now that it has actually been removed, so that a
            // failure earlier in this callback cannot make 'afterEach' re-add a shard that is
            // still part of the cluster.
            shardsToReAdd.push(st.shard1);

            fp.off();

            // Insert a marker event on the collection, now on shard2. The stream must deliver it
            // once it has retried the initial open.
            assert.commandWorked(coll.insert({_id: markerId}));
            awaitStream();

            const entries = checkLog
                .getGlobalLog(st.s)
                .slice(logOffsetBefore)
                .map(tryParseLogLine)
                .filter((entry) => entry !== null);

            // The initial data shard open must have failed with 'ShardNotFound' while the config
            // server cursor was open and no data shard cursor was open.
            const shardNotFoundEntries = entries.filter((entry) => entry.id === 10657542);
            assert.gt(
                shardNotFoundEntries.length,
                0,
                "expected the initial data shard open to fail with 'ShardNotFound'",
            );
            for (const entry of shardNotFoundEntries) {
                assert.eq(
                    [],
                    entry.attr.currentlyTargetedDataShards,
                    "expected no data shard cursor to be open when 'ShardNotFound' was caught",
                    {entry},
                );
            }

            // The retried segment start must not have tried to open the config server cursor a
            // second time while it was still open.
            const tripwireEntries = entries.filter((entry) => entry.id === 4457000);
            assert.eq(
                0,
                tripwireEntries.length,
                "the retry must not re-open the already-open config server cursor",
                {tripwireEntries},
            );
        });
    });
});
