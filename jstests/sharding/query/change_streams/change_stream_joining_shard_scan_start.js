/**
 * Confirms that a shard whose data cursor joins an already-open change stream scans from that
 * shard's own resume point (the placement change time), not from the stream's original position and
 * not from an internal end-of-transaction backfill floor that the rebuilt stream's command carries.
 *
 * This complements change_stream_db_absent_scan_start.js, which covers the same behavior when the
 * stream is opened while its database is absent. Here the stream is already open on a sharded
 * collection and a new shard joins it through a reshardCollection.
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
import {withFailPoint} from "jstests/libs/fail_point_util.js";
import {
    collectUntilSentinel,
    getClusterTime,
    itWhenEndOfTransactionIsUsable,
    oplogScanStart,
    shardCommandAttrsSince,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {
    InsertDocCommand,
    ReshardCollectionCommand,
    ShardCollectionCommand,
} from "jstests/libs/util/change_stream/change_stream_commands.js";

describe("a shard that joins an already-open change stream", function () {
    const dbName = jsTestName();
    const collName = "coll";
    // Documents carry 'a' so the reshard to key 'a' can redistribute them. The setup below splits
    // them into one chunk on shard0 and one on shard1, leaving shard2 free for the reshard to add.
    const docs = [
        {_id: -2, a: -2},
        {_id: 2, a: 2},
    ];
    // Sentinel documents bound the stream before and after the reshard, so the stream proves it has
    // processed everything up to that point.
    const initialSentinelId = 99;
    const sentinelId = 100;

    let st;
    let mongos;
    let allShards;

    before(function () {
        st = new ShardingTest({
            shards: 3,
            rs: {nodes: 1, setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1}},
        });
        st.stopBalancer();
        mongos = st.s;
        allShards = assert.commandWorked(mongos.adminCommand({listShards: 1})).shards;

        // Record the command the router builds for each data shard.
        assert.commandWorked(
            mongos.adminCommand({setParameter: 1, logComponentVerbosity: {query: {verbosity: 3}}}),
        );
    });

    after(function () {
        st.stop();
    });

    // Recreates the database and shards the collection so that it initially has one chunk on each of
    // shard0 and shard1.
    function setupShardedCollection() {
        assert.commandWorked(mongos.getDB(dbName).dropDatabase());
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
        );
        new ShardCollectionCommand({
            dbName,
            collName,
            shardSet: allShards,
            collectionCtx: {exists: false},
            shardKey: {_id: 1},
        }).execute(mongos);
        new InsertDocCommand({
            dbName,
            collName,
            collectionCtx: {exists: true, shardKeySpec: {_id: 1}},
            documents: docs,
        }).execute(mongos);
        assert.commandWorked(
            mongos.adminCommand({split: `${dbName}.${collName}`, middle: {_id: 0}}),
        );
        assert.commandWorked(
            mongos.adminCommand({
                moveChunk: `${dbName}.${collName}`,
                find: {_id: 2},
                to: st.shard1.shardName,
                _waitForDelete: true,
            }),
        );
    }

    // Reshards the collection onto shard1 and shard2, so that shard2 joins the stream's cursor set
    // while shard0's cursor is closed.
    function reshardOntoNewShard() {
        // The reshard helper reads each shard's '_id' from the shard objects, so use the entries
        // returned by 'listShards' rather than the 'st.shardN' handles.
        new ReshardCollectionCommand({
            dbName,
            collName,
            shardSet: [allShards[1], allShards[2]],
            collectionCtx: {exists: true, shardKeySpec: {_id: 1}},
            shardKey: {a: 1},
            numInitialChunks: 2,
        }).execute(mongos);
    }

    // Inserts a non-transactional sentinel into the watched collection. Delivering it through the
    // stream proves the stream has processed everything before it.
    function insertSentinel(id) {
        assert.commandWorked(
            mongos.getDB(dbName).getCollection(collName).insertOne({_id: id, a: id}),
        );
    }

    it("scans from the placement change time after a reshardCollection", function () {
        setupShardedCollection();

        withChangeStreamTest(mongos.getDB(dbName), (cst) => {
            // The stream's original position, which must not be the joining shard's scan start.
            const t0 = getClusterTime(mongos.getDB("admin"));

            const cursor = cst.startWatchingChanges({
                pipeline: [{$changeStream: {version: "v2", startAtOperationTime: t0}}],
                collection: collName,
            });

            // Open the stream's own initial data shard cursors and prove it by delivering a
            // sentinel, so the commands logged below are only the joining shard's.
            insertSentinel(initialSentinelId);
            collectUntilSentinel(cst, cursor, collName, initialSentinelId);
            const logOffset = checkLog.getGlobalLog(mongos).length;

            // Add shard2 to the collection, so its cursor joins the already-open stream.
            reshardOntoNewShard();

            // Deliver a sentinel so the stream processes the placement change and opens the joining
            // cursor.
            insertSentinel(sentinelId);
            collectUntilSentinel(cst, cursor, collName, sentinelId);

            const commands = shardCommandAttrsSince(mongos, logOffset);
            assert.gt(commands.length, 0, "the router did not log a command for the joining shard");
            for (const attr of commands) {
                const scanStart = oplogScanStart(attr);
                assert.gt(
                    scanStart,
                    t0,
                    "a shard that joins after a reshardCollection must scan from the placement " +
                        "change time, not from the stream's original position",
                    {attr, scanStart, t0},
                );
            }
        });
    });

    // Synthetic: the floor is injected by the test-only
    // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT commitTimestamp.
    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "does not inherit the end-of-transaction backfill floor after a reshardCollection",
        function () {
            setupShardedCollection();

            // The fail point lets the client set the internal-only 'backfillingStartAtOperationTime'
            // field, so the stream behaves like one rebuilt after an end-of-transaction lookback.
            withFailPoint(mongos, "allowClientBackfillingStartAtOperationTime", () => {
                withChangeStreamTest(mongos.getDB(dbName), (cst) => {
                    // The stream's original position, which must not be the joining shard's scan start.
                    const t0 = getClusterTime(mongos.getDB("admin"));
                    // The internal end-of-transaction backfill floor. It is set to the stream's start
                    // rather than to a strictly earlier time: a floor below the resume point makes the
                    // shard scan events that predate the resume token, which the resume-check stage
                    // rejects. A joining shard that inherits the floor would scan from it (the stream's
                    // start) rather than from the placement change time, which the assertion below
                    // detects.
                    const backfillFloor = t0;

                    const cursor = cst.startWatchingChanges({
                        pipeline: [
                            {
                                $changeStream: {
                                    version: "v2",
                                    startAtOperationTime: t0,
                                    backfillingStartAtOperationTime: backfillFloor,
                                },
                            },
                        ],
                        collection: collName,
                    });

                    // Open the stream's own initial data shard cursors and prove it by delivering a
                    // sentinel. Those shards keep the backfill floor and are not checked below.
                    insertSentinel(initialSentinelId);
                    collectUntilSentinel(cst, cursor, collName, initialSentinelId);
                    const logOffset = checkLog.getGlobalLog(mongos).length;

                    // Add shard2 to the collection, so its cursor joins the already-open stream.
                    reshardOntoNewShard();

                    insertSentinel(sentinelId);
                    collectUntilSentinel(cst, cursor, collName, sentinelId);

                    const commands = shardCommandAttrsSince(mongos, logOffset);
                    assert.gt(
                        commands.length,
                        0,
                        "the router did not log a command for the joining shard",
                    );
                    for (const attr of commands) {
                        const scanStart = oplogScanStart(attr);
                        assert.gt(
                            scanStart,
                            t0,
                            "a shard that joins an already-open stream must not inherit the " +
                                "end-of-transaction backfill floor of the rebuilt stream",
                            {attr, scanStart, t0, backfillFloor},
                        );
                    }
                });
            });
        },
    );
});
