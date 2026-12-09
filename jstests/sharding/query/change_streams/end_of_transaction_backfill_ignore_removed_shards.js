/**
 * Confirms that a change stream rebuilt with an internal 'backfillingStartAtOperationTime' keeps
 * that backfill point for its own initial cursor set even when the set is opened later than the
 * stream's resume point.
 *
 * In ignore-removed-shards mode the first segment opens at 'openCursorAt', which is later than the
 * resume point when the placement at the resume point references only removed shards. That later
 * time must not make the initial cursor set look like a shard that joined an already-open stream,
 * otherwise the backfill point is dropped and the stream scans from the resume point instead.
 *
 * The 'allowClientBackfillingStartAtOperationTime' fail point lets the test set the internal
 * backfill point directly, so it does not need to drive a real end-of-transaction lookback. The
 * router logs the command it builds for each shard ("Built pipeline command for data shard", LOGV2
 * 10657554) at query verbosity 3, which this test reads to check the scan start.
 *
 * @tags: [
 *   assumes_balancer_off,
 *   assumes_stable_shard_list,
 *   config_shard_incompatible,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   requires_fcv_90,
 *   requires_sharding,
 *   uses_change_streams,
 * ]
 */

import {after, before, describe} from "jstests/libs/mochalite.js";
import {withFailPoint} from "jstests/libs/fail_point_util.js";
import {
    collectUntilSentinel,
    getBackfillFloorAfterPlacementHistoryInit,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    oplogScanStart,
    removeShardFromCluster,
    shardCommandAttrsSince,
    waitForClusterTime,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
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

describe("a backfilled change stream in ignore-removed-shards mode", function () {
    const dbName = jsTestName();
    const collName = "coll";
    const sentinelId = "sentinel";
    const noops = {writePeriodicNoops: true, periodicNoopIntervalSecs: 1};

    let st;
    let mongos;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            configOptions: {setParameter: noops},
            rs: {nodes: 1, setParameter: noops},
            // The router logs the command it builds for each shard ("Built pipeline command for
            // data shard") at query verbosity 3; the test reads those logs to check the scan start.
            mongosOptions: {
                setParameter: {logComponentVerbosity: tojson({query: {verbosity: 3}})},
            },
        });
        st.stopBalancer();
        mongos = st.s;
    });

    after(function () {
        st.stop();
    });

    // Moves the collection off shard0 and removes shard0, so that the placement at 't0' references
    // only the removed shard. Returns 't0', a point in time at which the collection is entirely on
    // shard0, and 'backfillFrom', the internal backfill point the stream is opened with.
    function setupRemovedShardPlacement() {
        assert.commandWorked(
            mongos.adminCommand({
                enableSharding: dbName,
                primaryShard: st.shard0.shardName,
            }),
        );
        const coll = mongos.getDB(dbName).getCollection(collName);
        assert.commandWorked(
            mongos.adminCommand({shardCollection: coll.getFullName(), key: {_id: 1}}),
        );
        // 'shardCollection' places the collection's single chunk on the primary shard (shard0), so
        // the whole collection is on shard0.

        // 't0' is a point in time at which the collection is entirely on shard0.
        const backfillFrom = getBackfillFloorAfterPlacementHistoryInit(
            st,
            mongos.getDB(dbName),
            coll.getFullName(),
        );
        const t0 = waitForClusterTime(mongos.getDB(dbName), st);

        // Move the collection off shard0 and remove shard0. The first segment then opens at the time
        // the collection moved, which is later than 't0'.
        assert.commandWorked(
            mongos.adminCommand({
                moveChunk: coll.getFullName(),
                find: {_id: 0},
                to: st.shard1.shardName,
                _waitForDelete: true,
            }),
        );
        assert.commandWorked(mongos.adminCommand({movePrimary: dbName, to: st.shard1.shardName}));
        removeShardFromCluster(st, st.shard0.shardName);

        return {coll, t0, backfillFrom};
    }

    // Synthetic: the backfill floor is injected by the test-only
    // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT commitTimestamp.
    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "keeps the backfill start when the first segment opens after the resume point",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const {coll, t0, backfillFrom} = setupRemovedShardPlacement();

                    // The fail point lets the client set the internal-only 'backfillingStartAtOperationTime'
                    // field, so the stream behaves like one rebuilt after an end-of-transaction lookback.
                    withFailPoint(mongos, "allowClientBackfillingStartAtOperationTime", () => {
                        withChangeStreamTest(mongos.getDB(dbName), (cst) => {
                            // Only consider shard commands built from here on.
                            const logOffset = checkLog.getGlobalLog(mongos).length;

                            const cursor = cst.startWatchingChanges({
                                pipeline: [
                                    {
                                        $changeStream: {
                                            startAtOperationTime: t0,
                                            ignoreRemovedShards: true,
                                            backfillingStartAtOperationTime: backfillFrom,
                                        },
                                    },
                                ],
                                collection: collName,
                            });

                            // Drive the stream until it delivers the sentinel, which proves the router
                            // opened (and logged) the shard's cursor.
                            assert.commandWorked(coll.insertOne({_id: sentinelId}));
                            collectUntilSentinel(cst, cursor, collName, sentinelId);

                            const commands = shardCommandAttrsSince(mongos, logOffset);
                            assert.gt(
                                commands.length,
                                0,
                                "the router did not log a command for the data shard",
                            );
                            for (const attr of commands) {
                                assert.eq(
                                    oplogScanStart(attr),
                                    backfillFrom,
                                    "the stream's own initial cursor set must keep the internal backfill " +
                                        "start even when it is opened after the resume point",
                                    {attr, backfillFrom},
                                );
                            }
                        });
                    });
                },
            );
        },
    );
});
