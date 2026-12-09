/**
 * Confirms that a shard which joins an already-open change stream does not inherit the internal
 * 'backfillingStartAtOperationTime' of an earlier end-of-transaction lookback rebuild.
 *
 * The internal 'backfillingStartAtOperationTime' field is normally set only by the router's
 * transparent rebuild. The 'allowClientBackfillingStartAtOperationTime' fail point lets a test set
 * it directly, so the stream scans the oplog from an earlier point than its resume point. When a new
 * shard joins the stream afterwards, the router builds that shard's cursor command from the rebuilt
 * stream's command, which still carries the field. The new shard must scan from its own resume
 * point, not from the stale backfill floor, so the field must be dropped for it.
 *
 * The router logs the command it builds for each shard ("Built pipeline command for data shard",
 * LOGV2 10657554) at query verbosity 3, which this test reads to check the scan start.
 *
 * @tags: [
 *   assumes_stable_shard_list,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   requires_fcv_90,
 *   requires_sharding,
 *   uses_change_streams,
 * ]
 */

import {after, before, describe} from "jstests/libs/mochalite.js";
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {
    collectUntilSentinel,
    getBackfillFloorAfterPlacementHistoryInit,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    oplogScanStart,
    shardCommandAttrsSince,
    waitForClusterTime,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

// Skip before starting the cluster in configurations that cannot run this test: implicit v1 change
// streams (the 'showEndOfTransaction' option needs the v2 reader) and multiversion suites (the
// option does not exist on every binary). Whether the feature flag is enabled on all nodes can
// only be checked once the cluster is up; see the 'isEndOfTransactionUsable' check below.
if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("a shard that joins a backfilled change stream", function () {
    const dbName = jsTestName();
    const collName = "coll";
    const sentinelId = "sentinel";
    const noops = {writePeriodicNoops: true, periodicNoopIntervalSecs: 1};

    let st;
    let mongos;
    let newShard = null;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            configOptions: {setParameter: noops},
            rs: {nodes: 1, setParameter: noops},
        });
        st.stopBalancer();
        mongos = st.s;
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
        );
    });

    after(function () {
        st.stop();
        if (newShard) {
            newShard.stopSet();
        }
    });

    function toTimestamp(extended) {
        return Timestamp(extended.$timestamp.t, extended.$timestamp.i);
    }

    // Synthetic: the backfill floor is injected by the test-only
    // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT commitTimestamp.
    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "does not inherit the backfill start",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    // Record the command the router builds for each shard.
                    assert.commandWorked(
                        mongos.adminCommand({
                            setParameter: 1,
                            logComponentVerbosity: {query: {verbosity: 3}},
                        }),
                    );

                    st.shardColl(
                        mongos.getDB(dbName).getCollection(collName),
                        {_id: 1},
                        {_id: 10},
                        {_id: 10},
                    );

                    const backfillFrom = getBackfillFloorAfterPlacementHistoryInit(
                        st,
                        mongos.getDB("admin"),
                        `${dbName}.init`,
                    );
                    const t0 = waitForClusterTime(mongos.getDB(dbName), st);

                    const failPoints = [
                        configureFailPoint(mongos, "allowClientBackfillingStartAtOperationTime"),
                        configureFailPoint(st.shard0, "allowClientBackfillingStartAtOperationTime"),
                        configureFailPoint(st.shard1, "allowClientBackfillingStartAtOperationTime"),
                    ];
                    try {
                        withChangeStreamTest(mongos.getDB(dbName), (cst) => {
                            const cursor = cst.startWatchingChanges({
                                pipeline: [
                                    {
                                        $changeStream: {
                                            startAtOperationTime: t0,
                                            backfillingStartAtOperationTime: backfillFrom,
                                        },
                                    },
                                ],
                                collection: collName,
                            });

                            // Only consider shard commands built from here on, so the stream's own initial
                            // cursor set (which legitimately scans from the backfill floor) is excluded.
                            const logOffset = checkLog.getGlobalLog(mongos).length;

                            // Add a shard and move a chunk of the watched collection onto it, so the stream
                            // targets the new shard and the router builds its cursor command.
                            newShard = new ReplSetTest({
                                name: jsTestName() + "_newShard",
                                nodes: 1,
                                nodeOptions: {shardsvr: "", setParameter: noops},
                            });
                            newShard.startSet();
                            newShard.initiate();
                            const addRes = assert.commandWorked(
                                mongos.adminCommand({addShard: newShard.getURL()}),
                            );
                            assert.commandWorked(
                                mongos.adminCommand({
                                    moveChunk: dbName + "." + collName,
                                    find: {_id: 10},
                                    to: addRes.shardAdded,
                                }),
                            );

                            // Drive the stream past the placement change so the router opens the new
                            // shard's cursor, and deliver the sentinel from that shard to prove the cursor
                            // was opened there. The assertion below reads the command the router built for
                            // the shard, since dropping the inherited backfill floor is the router's job.
                            assert.commandWorked(
                                mongos
                                    .getDB(dbName)
                                    .getCollection(collName)
                                    .insertOne({_id: sentinelId}),
                            );
                            collectUntilSentinel(cst, cursor, collName, sentinelId);

                            // A shard that joins later opens its cursor at a resume point past the stream's
                            // start point, so its command must not scan from the inherited backfill floor.
                            const newShardCommands = shardCommandAttrsSince(
                                mongos,
                                logOffset,
                            ).filter(
                                (attr) => timestampCmp(toTimestamp(attr.atClusterTime), t0) > 0,
                            );
                            assert.gt(
                                newShardCommands.length,
                                0,
                                "the router did not log a command for the new shard",
                            );
                            for (const attr of newShardCommands) {
                                const scanStart = oplogScanStart(attr);
                                assert.gt(
                                    timestampCmp(scanStart, backfillFrom),
                                    0,
                                    "a shard that joins an already-open stream must not inherit the " +
                                        "internal backfill start",
                                    {scanStart, backfillFrom},
                                );
                            }
                        });
                    } finally {
                        failPoints.forEach((fp) => fp.off());
                    }
                },
            );
        },
    );
});
