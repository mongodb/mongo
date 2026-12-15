/**
 * @tags: [
 *   assumes_balancer_off,
 *   config_shard_incompatible,
 *   do_not_run_in_whole_cluster_passthrough,
 *   do_not_run_in_whole_db_passthrough,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   requires_fcv_90,
 *   requires_sharding,
 *   uses_change_streams,
 *   uses_parallel_shell,
 * ]
 */

import {configureFailPoint, withFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {
    collectUntilSentinel,
    configServerPipelineAttrsSince,
    getBackfillFloorAfterPlacementHistoryInit,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    oplogScanStart,
    removeShardFromCluster,
    V2TargeterLogCodes,
    waitForClusterTime,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change streams are not usable");
    quit();
}

describe("config server cursor during an end-of-transaction backfill lookback", function () {
    const dbName = jsTestName();
    const collName = "coll";
    const newDbName = dbName + "_new";
    const tempDbName = dbName + "_temp";
    const retryDbName = dbName + "_retry";
    const laterDbName = dbName + "_later";
    const sentinelId = "sentinel";
    const noops = {writePeriodicNoops: true, periodicNoopIntervalSecs: 1};
    const kRamLogMaxLines = 100000;
    const kRamLogMaxSizeBytes = 8 * 1024 * 1024;

    let st;
    let mongos;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            configOptions: {setParameter: noops},
            rs: {nodes: 1, setParameter: noops},
            mongosOptions: {
                setParameter: {
                    ramLogMaxLines: kRamLogMaxLines,
                    ramLogMaxSizeBytes: kRamLogMaxSizeBytes,
                },
            },
            other: {enableBalancer: false},
        });
        st.stopBalancer();
        mongos = st.s;
        assert.commandWorked(
            mongos.adminCommand({
                setParameter: 1,
                logComponentVerbosity: {query: {verbosity: 3}},
            }),
        );
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
        );
        st.shardColl(mongos.getDB(dbName).getCollection(collName), {_id: 1}, {_id: 10}, {_id: 10});
    });

    after(function () {
        st?.stop();
    });

    function toTimestamp(extended) {
        return Timestamp(extended.$timestamp.t, extended.$timestamp.i);
    }

    function configureBackfillFailPoints(extraShards = [], cluster = st) {
        return [cluster.s, cluster.shard0, cluster.shard1, ...extraShards].map((conn) =>
            configureFailPoint(conn, "allowClientBackfillingStartAtOperationTime"),
        );
    }

    function startAdditionalShard(name) {
        const shard = new ReplSetTest({
            name,
            nodes: 1,
            nodeOptions: {shardsvr: "", setParameter: noops},
        });
        shard.startSet();
        shard.initiate();
        return shard;
    }

    function addAdditionalShard(shard) {
        const addRes = assert.commandWorked(mongos.adminCommand({addShard: shard.getURL()}));
        shard.shardName = addRes.shardAdded;
        return shard.shardName;
    }

    function stopAdditionalShard(shard) {
        if (!shard) {
            return;
        }
        try {
            if (shard.shardName && mongos.getDB("config").shards.findOne({_id: shard.shardName})) {
                removeShardFromCluster(st, shard.shardName);
            }
        } finally {
            shard.stopSet();
        }
    }

    function startClusterStream(cst, t0, backfillFrom, {ignoreRemovedShards = false} = {}) {
        const stage = {startAtOperationTime: t0, ignoreRemovedShards};
        if (backfillFrom) {
            stage.backfillingStartAtOperationTime = backfillFrom;
        }
        return cst.startWatchingAllChangesForCluster({cursor: {batchSize: 0}}, stage);
    }

    function clusterPlacementRefreshAttrsBetween(from, to) {
        return checkLog
            .getGlobalLog(mongos)
            .map((line) => {
                try {
                    return JSON.parse(line);
                } catch (e) {
                    return null;
                }
            })
            .filter(
                (entry) =>
                    entry !== null &&
                    entry.id === V2TargeterLogCodes.kClusterPlacementRefresh &&
                    timestampCmp(toTimestamp(entry.attr.atClusterTime), from) > 0 &&
                    timestampCmp(toTimestamp(entry.attr.atClusterTime), to) < 0,
            )
            .map((entry) => entry.attr);
    }

    function assertConfigCursorAtFloor(attrs, floor, t0) {
        assert.gt(attrs.length, 0, "the router did not log a config server pipeline", {attrs});
        const attr = attrs[0];
        assert.eq(floor, toTimestamp(attr.backfillFrom), {attr});
        assert.eq(t0, toTimestamp(attr.atClusterTime), {attr});
        assert.eq(floor, oplogScanStart({pipeline: attr.pipeline}), {attr});
    }

    function getWholeClusterTargetShards(atClusterTime, cluster = st) {
        const res = cluster.configRS.getPrimary().getDB("admin").runCommand({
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

    function startWholeClusterStreamWithBackfillAwaitingMarker(
        mongosConn,
        t0,
        backfillFrom,
        markerId,
        comment,
    ) {
        return startParallelShell(
            funWithArgs(
                function (t0, backfillFrom, markerId, comment) {
                    const streamDb = db.getSiblingDB("admin");
                    const res = assert.commandWorked(
                        streamDb.runCommand({
                            aggregate: 1,
                            pipeline: [
                                {
                                    $changeStream: {
                                        startAtOperationTime: t0,
                                        backfillingStartAtOperationTime: backfillFrom,
                                        allChangesForCluster: true,
                                        ignoreRemovedShards: true,
                                    },
                                },
                            ],
                            cursor: {batchSize: 0},
                            comment,
                        }),
                    );
                    const cursorId = res.cursor.id;
                    const collection = res.cursor.ns.substring(res.cursor.ns.indexOf(".") + 1);

                    let found = false;
                    try {
                        assert.soon(() => {
                            const batch = assert.commandWorked(
                                streamDb.runCommand({
                                    getMore: cursorId,
                                    collection,
                                    batchSize: 100,
                                    maxTimeMS: 2000,
                                }),
                            );
                            found = batch.cursor.nextBatch.some(
                                (doc) =>
                                    doc.operationType === "insert" &&
                                    doc.documentKey &&
                                    doc.documentKey._id === markerId,
                            );
                            return found || batch.cursor.id.toString() === "0";
                        }, "expected the change stream to deliver the marker event");
                        assert(found, "change stream did not deliver the marker event");
                    } finally {
                        assert.commandWorked(
                            streamDb.runCommand({killCursors: collection, cursors: [cursorId]}),
                        );
                    }
                },
                t0,
                backfillFrom,
                markerId,
                comment,
            ),
            mongosConn.port,
        );
    }

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB("admin"),
        "opens the config cursor at the floor when a shard is added inside [F, T0)",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const backfillFrom = getBackfillFloorAfterPlacementHistoryInit(
                        st,
                        mongos.getDB("admin"),
                        `${dbName}.${collName}`,
                    );
                    let extraShard = null;
                    const failPoints = [];
                    try {
                        extraShard = startAdditionalShard(jsTestName() + "_newShard");
                        failPoints.push(...configureBackfillFailPoints([extraShard.getPrimary()]));
                        const shardName = addAdditionalShard(extraShard);
                        assert.commandWorked(
                            mongos.adminCommand({
                                enableSharding: newDbName,
                                primaryShard: shardName,
                            }),
                        );
                        assert.commandWorked(mongos.getDB(newDbName).createCollection(collName));

                        const t0 = waitForClusterTime(mongos.getDB("admin"), st);
                        assert.gt(timestampCmp(t0, backfillFrom), 0);

                        const logOffset = checkLog.getGlobalLog(mongos).length;
                        withChangeStreamTest(mongos.getDB("admin"), (cst) => {
                            const cursor = startClusterStream(cst, t0, backfillFrom);
                            assert.commandWorked(
                                mongos
                                    .getDB(newDbName)
                                    .getCollection(collName)
                                    .insertOne({_id: sentinelId}),
                            );
                            collectUntilSentinel(cst, cursor, collName, sentinelId);
                            assertConfigCursorAtFloor(
                                configServerPipelineAttrsSince(mongos, logOffset),
                                backfillFrom,
                                t0,
                            );
                            assert.gt(
                                clusterPlacementRefreshAttrsBetween(backfillFrom, t0).length,
                                0,
                                "the config server did not report a placement change inside [F, T0)",
                            );
                        });
                    } finally {
                        failPoints.forEach((fp) => fp.off());
                        stopAdditionalShard(extraShard);
                    }
                },
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB("admin"),
        "opens the config cursor at the floor when a shard is removed inside [F, T0)",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const backfillFrom = getBackfillFloorAfterPlacementHistoryInit(
                        st,
                        mongos.getDB("admin"),
                        `${dbName}.${collName}`,
                    );
                    let extraShard = null;
                    const failPoints = [];
                    try {
                        extraShard = startAdditionalShard(jsTestName() + "_tempShard");
                        failPoints.push(...configureBackfillFailPoints());
                        const shardName = addAdditionalShard(extraShard);
                        assert.commandWorked(
                            mongos.adminCommand({
                                enableSharding: tempDbName,
                                primaryShard: shardName,
                            }),
                        );
                        assert.commandWorked(
                            mongos.adminCommand({movePrimary: tempDbName, to: st.shard0.shardName}),
                        );
                        removeShardFromCluster(st, shardName);

                        const t0 = waitForClusterTime(mongos.getDB("admin"), st);
                        assert.gt(timestampCmp(t0, backfillFrom), 0);

                        const logOffset = checkLog.getGlobalLog(mongos).length;
                        withChangeStreamTest(mongos.getDB("admin"), (cst) => {
                            const cursor = startClusterStream(cst, t0, backfillFrom, {
                                ignoreRemovedShards: true,
                            });
                            assert.commandWorked(
                                mongos
                                    .getDB(dbName)
                                    .getCollection(collName)
                                    .insertOne({_id: "sentinel-remove"}),
                            );
                            collectUntilSentinel(cst, cursor, collName, "sentinel-remove");
                            assertConfigCursorAtFloor(
                                configServerPipelineAttrsSince(mongos, logOffset),
                                backfillFrom,
                                t0,
                            );
                        });
                    } finally {
                        failPoints.forEach((fp) => fp.off());
                        stopAdditionalShard(extraShard);
                    }
                },
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB("admin"),
        "does not change the config cursor start without a backfill floor",
        function () {
            const t0 = waitForClusterTime(mongos.getDB("admin"), st);
            const logOffset = checkLog.getGlobalLog(mongos).length;
            withChangeStreamTest(mongos.getDB("admin"), (cst) => {
                const cursor = startClusterStream(cst, t0);
                assert.commandWorked(
                    mongos
                        .getDB(dbName)
                        .getCollection(collName)
                        .insertOne({_id: "sentinel-no-backfill"}),
                );
                collectUntilSentinel(cst, cursor, collName, "sentinel-no-backfill");

                const attrs = configServerPipelineAttrsSince(mongos, logOffset);
                assert.gt(attrs.length, 0, "the router did not log a config server pipeline", {
                    attrs,
                });
                const attr = attrs[0];
                assert.eq(null, attr.backfillFrom, {attr});
                assert.eq(t0, toTimestamp(attr.atClusterTime), {attr});
                assert.eq(t0, oplogScanStart({pipeline: attr.pipeline}), {attr});
            });
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB("admin"),
        "does not rebuild the config cursor with the floor after a shard removal",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const backfillFrom = getBackfillFloorAfterPlacementHistoryInit(
                        st,
                        mongos.getDB("admin"),
                        `${dbName}.${collName}`,
                    );
                    let extraShard = null;
                    const failPoints = [];
                    try {
                        extraShard = startAdditionalShard(jsTestName() + "_segmentShard");
                        failPoints.push(...configureBackfillFailPoints([extraShard.getPrimary()]));
                        const shardName = addAdditionalShard(extraShard);
                        removeShardFromCluster(st, shardName);

                        const t0 = waitForClusterTime(mongos.getDB("admin"), st);
                        const logOffset = checkLog.getGlobalLog(mongos).length;
                        withChangeStreamTest(mongos.getDB("admin"), (cst) => {
                            const cursor = startClusterStream(cst, t0, backfillFrom, {
                                ignoreRemovedShards: true,
                            });

                            assert.commandWorked(
                                mongos
                                    .getDB(dbName)
                                    .getCollection(collName)
                                    .insertOne({_id: "sentinel-segment"}),
                            );
                            collectUntilSentinel(cst, cursor, collName, "sentinel-segment");
                            const attrs = configServerPipelineAttrsSince(mongos, logOffset);
                            assertConfigCursorAtFloor(attrs, backfillFrom, t0);
                            assert.eq(1, attrs.length, {attrs});
                        });
                    } finally {
                        failPoints.forEach((fp) => fp.off());
                        stopAdditionalShard(extraShard);
                    }
                },
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB("admin"),
        "keeps the floor when the initial config cursor is reopened after a failed data shard open",
        function () {
            if (TestData.runningWithConfigStepdowns) {
                jsTest.log.info("Skipping test under config stepdowns", {
                    name: "keeps the floor when the initial config cursor is reopened after a failed data shard open",
                });
                return;
            }
            let localSt = null;
            let localMongos = null;
            try {
                localSt = new ShardingTest({
                    name: jsTestName() + "_retry_fixture",
                    shards: 3,
                    configOptions: {setParameter: noops},
                    rs: {nodes: 1, setParameter: noops},
                    mongosOptions: {
                        setParameter: {
                            logComponentVerbosity: tojson({query: {verbosity: 3}}),
                            ramLogMaxLines: kRamLogMaxLines,
                            ramLogMaxSizeBytes: kRamLogMaxSizeBytes,
                        },
                    },
                    other: {enableBalancer: false},
                });
                localSt.stopBalancer();
                localMongos = localSt.s;

                runWithParamsAllNonConfigNodes(
                    localMongos.getDB("admin"),
                    {allowEndOfTransaction: true},
                    () => {
                        assert.commandWorked(
                            localMongos.adminCommand({
                                enableSharding: retryDbName,
                                primaryShard: localSt.shard1.shardName,
                            }),
                        );
                        assert.commandWorked(
                            localMongos.getDB(retryDbName).createCollection(collName),
                        );

                        const backfillFrom = getBackfillFloorAfterPlacementHistoryInit(
                            localSt,
                            localMongos.getDB("admin"),
                            `${retryDbName}.${collName}`,
                        );
                        const t0 = waitForClusterTime(localMongos.getDB("admin"), localSt);
                        assert.gt(timestampCmp(t0, backfillFrom), 0);
                        assert.sameMembers(
                            [localSt.shard1.shardName],
                            getWholeClusterTargetShards(t0, localSt),
                            "expected shard1 to be the only data shard at the stream start",
                        );

                        const failPoints = configureBackfillFailPoints([], localSt);
                        const logOffset = checkLog.getGlobalLog(localMongos).length;
                        const markerId = "sentinel-initial-retry";
                        const comment = "eot_config_server_initial_retry";
                        try {
                            withFailPoint(
                                localMongos,
                                "changeStreamTopologyV2HangBeforeOpeningCursors",
                                (fp) => {
                                    const awaitStream =
                                        startWholeClusterStreamWithBackfillAwaitingMarker(
                                            localMongos,
                                            t0,
                                            backfillFrom,
                                            markerId,
                                            comment,
                                        );

                                    fp.wait();
                                    removeShardFromCluster(
                                        localSt,
                                        localSt.shard1.shardName,
                                        () => {
                                            assert.commandWorked(
                                                localMongos.adminCommand({
                                                    movePrimary: retryDbName,
                                                    to: localSt.shard2.shardName,
                                                }),
                                            );
                                        },
                                    );

                                    fp.off();
                                    assert.commandWorked(
                                        localMongos
                                            .getDB(retryDbName)
                                            .getCollection(collName)
                                            .insertOne({_id: markerId}),
                                    );
                                    awaitStream();
                                },
                            );

                            const attrs = configServerPipelineAttrsSince(localMongos, logOffset);
                            assert.gte(2, attrs.length, {
                                attrs,
                                msg: "expected the config cursor to be reopened after the failed data shard open",
                            });
                            for (const attr of attrs) {
                                assert.eq(backfillFrom, toTimestamp(attr.backfillFrom), {attr});
                            }
                            assert.gt(timestampCmp(toTimestamp(attrs[1].atClusterTime), t0), 0, {
                                attrs,
                            });
                        } finally {
                            failPoints.forEach((fp) => fp.off());
                            assert.commandWorked(localMongos.getDB(retryDbName).dropDatabase());
                            localSt.restartShardClean(localSt.shard1);
                            assert.commandWorked(
                                localMongos.adminCommand({
                                    addShard: localSt.shard1.rs.getURL(),
                                    name: localSt.shard1.shardName,
                                }),
                            );
                        }
                    },
                );
            } finally {
                localSt?.stop();
            }
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB("admin"),
        "does not apply the floor to a config cursor opened after a bounded initial segment",
        function () {
            if (TestData.runningWithConfigStepdowns) {
                jsTest.log.info("Skipping test under config stepdowns", {
                    name: "does not apply the floor to a config cursor opened after a bounded initial segment",
                });
                return;
            }
            let localSt = null;
            let localMongos = null;
            try {
                localSt = new ShardingTest({
                    name: jsTestName() + "_later_fixture",
                    shards: 3,
                    configOptions: {setParameter: noops},
                    rs: {nodes: 1, setParameter: noops},
                    mongosOptions: {
                        setParameter: {
                            logComponentVerbosity: tojson({query: {verbosity: 3}}),
                            ramLogMaxLines: kRamLogMaxLines,
                            ramLogMaxSizeBytes: kRamLogMaxSizeBytes,
                        },
                    },
                    other: {enableBalancer: false},
                });
                localSt.stopBalancer();
                localMongos = localSt.s;

                runWithParamsAllNonConfigNodes(
                    localMongos.getDB("admin"),
                    {allowEndOfTransaction: true},
                    () => {
                        assert.commandWorked(
                            localMongos.adminCommand({
                                enableSharding: laterDbName,
                                primaryShard: localSt.shard1.shardName,
                            }),
                        );
                        assert.commandWorked(
                            localMongos.getDB(laterDbName).createCollection(collName),
                        );

                        const backfillFrom = getBackfillFloorAfterPlacementHistoryInit(
                            localSt,
                            localMongos.getDB("admin"),
                            `${laterDbName}.${collName}`,
                        );
                        const t0 = waitForClusterTime(localMongos.getDB("admin"), localSt);
                        assert.gt(timestampCmp(t0, backfillFrom), 0);
                        assert.sameMembers(
                            [localSt.shard1.shardName],
                            getWholeClusterTargetShards(t0, localSt),
                            "expected shard1 to be the only data shard at the stream start",
                        );

                        removeShardFromCluster(localSt, localSt.shard1.shardName, () => {
                            assert.commandWorked(
                                localMongos.adminCommand({
                                    movePrimary: laterDbName,
                                    to: localSt.shard2.shardName,
                                }),
                            );
                        });

                        const failPoints = configureBackfillFailPoints([], localSt);
                        const logOffset = checkLog.getGlobalLog(localMongos).length;
                        try {
                            withChangeStreamTest(localMongos.getDB("admin"), (cst) => {
                                const cursor = startClusterStream(cst, t0, backfillFrom, {
                                    ignoreRemovedShards: true,
                                });
                                const markerId = "sentinel-later-segment";
                                assert.commandWorked(
                                    localMongos
                                        .getDB(laterDbName)
                                        .getCollection(collName)
                                        .insertOne({_id: markerId}),
                                );
                                collectUntilSentinel(cst, cursor, collName, markerId);

                                const attrs = configServerPipelineAttrsSince(
                                    localMongos,
                                    logOffset,
                                );
                                assert.eq(1, attrs.length, {attrs});
                                const attr = attrs[0];
                                assert.eq(null, attr.backfillFrom, {attr});
                                assert.gt(timestampCmp(toTimestamp(attr.atClusterTime), t0), 0, {
                                    attr,
                                });
                                assert.eq(
                                    toTimestamp(attr.atClusterTime),
                                    oplogScanStart({pipeline: attr.pipeline}),
                                    {attr},
                                );
                            });
                        } finally {
                            failPoints.forEach((fp) => fp.off());
                            assert.commandWorked(localMongos.getDB(laterDbName).dropDatabase());
                            localSt.restartShardClean(localSt.shard1);
                            assert.commandWorked(
                                localMongos.adminCommand({
                                    addShard: localSt.shard1.rs.getURL(),
                                    name: localSt.shard1.shardName,
                                }),
                            );
                        }
                    },
                );
            } finally {
                localSt?.stop();
            }
        },
    );
});
