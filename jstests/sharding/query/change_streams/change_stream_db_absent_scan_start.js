/**
 * Confirms that when a change stream is opened while its database is absent, the data shard
 * cursors opened when the database is created scan from the database creation time, not from the
 * stream's original position. Those shards join an already-open stream, so they must not inherit
 * the stream's resume point or an internal backfill floor.
 *
 * The router logs the command it builds for each shard ("Built pipeline command for data shard",
 * LOGV2 10657554) at query verbosity 3, which this test reads to check the scan start.
 *
 * @tags: [
 *   assumes_balancer_off,
 *   assumes_stable_shard_list,
 *   config_shard_incompatible,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   requires_fcv_90,
 *   requires_sharding,
 *   uses_change_streams,
 * ]
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {
    collectUntilSentinel,
    getClusterTime,
    oplogScanStart,
    shardCommandAttrsSince,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

describe("a change stream opened while its database is absent", function () {
    const dbName = jsTestName();
    const collName = "coll";
    const sentinelId = "sentinel";

    let st;
    let mongos;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            rs: {nodes: 1, setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1}},
        });
        st.stopBalancer();
        mongos = st.s;
    });

    after(function () {
        st.stop();
    });

    it("scans from the database creation time, not the stream's start", function () {
        // Record the command the router builds for each shard.
        assert.commandWorked(
            mongos.adminCommand({setParameter: 1, logComponentVerbosity: {query: {verbosity: 3}}}),
        );

        // The database must not exist when the stream is opened.
        assert.commandWorked(mongos.getDB(dbName).dropDatabase());

        withChangeStreamTest(mongos.getDB(dbName), (cst) => {
            // The stream's original position, which must not be the shards' scan start.
            const t0 = getClusterTime(mongos.getDB("admin"));
            // Only consider shard commands built from here on.
            const logOffset = checkLog.getGlobalLog(mongos).length;

            const cursor = cst.startWatchingChanges({
                pipeline: [{$changeStream: {version: "v2", startAtOperationTime: t0}}],
                collection: collName,
            });

            // Create the database (a DatabaseCreated control event), which opens the data shard
            // cursors, then deliver the sentinel so the stream proves the router opened them.
            assert.commandWorked(
                mongos.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
            );
            assert.commandWorked(
                mongos.getDB(dbName).getCollection(collName).insertOne({_id: sentinelId}),
            );
            collectUntilSentinel(cst, cursor, collName, sentinelId);

            const commands = shardCommandAttrsSince(mongos, logOffset);
            assert.gt(commands.length, 0, "the router did not log a command for the data shard");
            for (const attr of commands) {
                const scanStart = oplogScanStart(attr);
                assert.gt(
                    scanStart,
                    t0,
                    "a shard that joins when the database is created must scan from the database " +
                        "creation time, not from the stream's original position",
                    {attr, scanStart, t0},
                );
            }
        });
    });

    it("scans from the database creation time in ignoreRemovedShards mode, not the stream's start", function () {
        assert.commandWorked(
            mongos.adminCommand({setParameter: 1, logComponentVerbosity: {query: {verbosity: 3}}}),
        );

        // The database must not exist when the stream is opened, so that the stream starts with no
        // data shard holding its data and only a config server cursor open.
        assert.commandWorked(mongos.getDB(dbName).dropDatabase());

        withChangeStreamTest(mongos.getDB(dbName), (cst) => {
            // The stream's original position, which must not be the shards' scan start.
            const t0 = getClusterTime(mongos.getDB("admin"));
            const logOffset = checkLog.getGlobalLog(mongos).length;

            const cursor = cst.startWatchingChanges({
                pipeline: [
                    {
                        $changeStream: {
                            version: "v2",
                            ignoreRemovedShards: true,
                            startAtOperationTime: t0,
                        },
                    },
                ],
                collection: collName,
            });

            // Create the database (a DatabaseCreated control event), which opens the data shard
            // cursors, then deliver the sentinel so the stream proves the router opened them. These
            // shards join an already-open stream, so they must scan from the database creation time,
            // not from the stream's original position or a stale backfill floor.
            assert.commandWorked(
                mongos.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
            );
            assert.commandWorked(
                mongos.getDB(dbName).getCollection(collName).insertOne({_id: sentinelId}),
            );
            collectUntilSentinel(cst, cursor, collName, sentinelId);

            const commands = shardCommandAttrsSince(mongos, logOffset);
            assert.gt(commands.length, 0, "the router did not log a command for the data shard");
            for (const attr of commands) {
                const scanStart = oplogScanStart(attr);
                assert.gt(
                    scanStart,
                    t0,
                    "in ignoreRemovedShards mode, a shard that joins when the database is created " +
                        "must scan from the database creation time, not from the stream's original " +
                        "position",
                    {attr, scanStart, t0},
                );
            }
        });
    });
});
