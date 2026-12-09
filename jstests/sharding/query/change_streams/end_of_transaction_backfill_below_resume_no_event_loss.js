/**
 * @tags: [
 *   assumes_balancer_off,
 *   assumes_stable_shard_list,
 *   config_shard_incompatible,
 *   do_not_run_in_whole_cluster_passthrough,
 *   do_not_run_in_whole_db_passthrough,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   requires_fcv_90,
 *   requires_sharding,
 *   uses_change_streams,
 *   uses_multi_shard_transaction,
 *   uses_transactions,
 * ]
 */

import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {
    latestCapCommitEntry,
    releaseHungCommit,
    startHungShardedTransaction,
    waitForHungCommit,
} from "jstests/libs/query/change_stream_end_of_transaction_util.js";
import {
    collectUntilSentinel,
    getBackfillFloorAfterPlacementHistoryInit,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    oplogScanStart,
    shardCommandAttrsSince,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("lookback retarget does not lose backfill events", function () {
    const dbName = jsTestName();
    const dbB = dbName + "_b";
    const collName = "coll";
    const noops = {writePeriodicNoops: true, periodicNoopIntervalSecs: 1};

    let st;
    let mongos;
    let shard0;
    let shard1;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            configOptions: {setParameter: noops},
            rs: {nodes: 1, setParameter: noops},
            mongosOptions: {
                setParameter: {logComponentVerbosity: tojson({query: {verbosity: 3}})},
            },
            other: {enableBalancer: false},
        });
        st.stopBalancer();
        mongos = st.s;
        shard0 = st.shard0;
        shard1 = st.shard1;
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbName, primaryShard: shard0.shardName}),
        );
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbB, primaryShard: shard1.shardName}),
        );
        assert.commandWorked(mongos.getDB(dbB).getCollection(collName).insertOne({_id: 0}));
    });

    after(function () {
        st.stop();
    });

    function toTimestamp(extended) {
        return Timestamp(extended.$timestamp.t, extended.$timestamp.i);
    }

    // Synthetic: the backfill floor is injected by the test-only
    // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT commitTimestamp.
    // A real transaction participating in the watched collection would block the moveChunk DDL
    // placed between that floor and the resume point.
    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "delivers the endOfTransaction event through a below-resume placement change",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const db = mongos.getDB(dbName);
                    const coll = db.getCollection(collName);
                    assert.commandWorked(db.createCollection(collName));
                    assert.commandWorked(
                        mongos.adminCommand({
                            shardCollection: coll.getFullName(),
                            key: {_id: 1},
                        }),
                    );

                    const backfillFrom = getBackfillFloorAfterPlacementHistoryInit(
                        st,
                        mongos.getDB("admin"),
                        coll.getFullName(),
                    );
                    for (const to of [shard1.shardName, shard0.shardName]) {
                        assert.commandWorked(
                            mongos.adminCommand({
                                moveChunk: coll.getFullName(),
                                find: {_id: 1},
                                to,
                                _waitForDelete: true,
                            }),
                        );
                    }

                    let t0;
                    let logOffset;
                    let txnThread = null;
                    try {
                        txnThread = startHungShardedTransaction({
                            mongos,
                            dbA: dbName,
                            dbB,
                            coll: collName,
                            id: "txn",
                            shardToHangHost: shard0.host,
                        });
                        waitForHungCommit(shard0);
                        const entry = latestCapCommitEntry(shard1, `${dbB}.${collName}`);
                        t0 = Timestamp(entry.ts.getTime(), entry.ts.getInc() + 1);

                        const failPoints = [
                            configureFailPoint(
                                mongos,
                                "allowClientBackfillingStartAtOperationTime",
                            ),
                            configureFailPoint(
                                shard0,
                                "allowClientBackfillingStartAtOperationTime",
                            ),
                            configureFailPoint(
                                shard1,
                                "allowClientBackfillingStartAtOperationTime",
                            ),
                        ];
                        try {
                            withChangeStreamTest(db, (cst) => {
                                logOffset = checkLog.getGlobalLog(mongos).length;
                                const cursor = cst.startWatchingChanges({
                                    pipeline: [
                                        {
                                            $changeStream: {
                                                startAtOperationTime: t0,
                                                backfillingStartAtOperationTime: backfillFrom,
                                                showEndOfTransaction: "required",
                                            },
                                        },
                                    ],
                                    collection: collName,
                                });
                                releaseHungCommit(shard0);
                                txnThread.join();
                                txnThread = null;
                                const sentinelId = "sentinel";
                                assert.commandWorked(coll.insertOne({_id: sentinelId}));
                                const events = collectUntilSentinel(
                                    cst,
                                    cursor,
                                    collName,
                                    sentinelId,
                                );
                                const eotEvents = events.filter(
                                    (event) => event.operationType === "endOfTransaction",
                                );
                                assert.eq(
                                    1,
                                    eotEvents.length,
                                    "the endOfTransaction event from the lookback was lost",
                                    {events},
                                );
                            });

                            const opens = shardCommandAttrsSince(mongos, logOffset);
                            assert(opens.length > 0, "the router did not build any shard commands");
                            const openTimes = opens.map((attr) => toTimestamp(attr.atClusterTime));
                            assert.eq(
                                0,
                                timestampCmp(openTimes[0], t0),
                                "the first data shard open was not at the resume point",
                                {openTimes, t0},
                            );
                            const belowResume = opens.filter((attr) => {
                                const at = toTimestamp(attr.atClusterTime);
                                return (
                                    timestampCmp(at, backfillFrom) > 0 && timestampCmp(at, t0) < 0
                                );
                            });
                            assert(
                                belowResume.length > 0,
                                "no below-resume retarget was observed",
                                {openTimes, backfillFrom, t0},
                            );
                            for (const attr of belowResume) {
                                assert.eq(
                                    toTimestamp(attr.atClusterTime),
                                    oplogScanStart(attr),
                                    "a below-resume cursor did not scan from its open time",
                                    {attr},
                                );
                            }
                        } finally {
                            failPoints.forEach((fp) => fp.off());
                        }
                    } finally {
                        releaseHungCommit(shard0);
                        if (txnThread) {
                            txnThread.join();
                        }
                    }
                },
            );
        },
    );
});
