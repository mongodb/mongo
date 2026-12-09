/**
 * Confirms that a placement-change control event inside the lookback range of an end-of-transaction
 * backfill rebuild reaches the router and retargets its shard cursors.
 *
 * The router rebuilds a change stream from an older lookback floor F when it must reconstruct a
 * multi-shard transaction's accounting state. During that rebuild each shard scans the oplog range
 * [F, T0), where T0 is the stream's resume point. A placement change (moveChunk, movePrimary, and
 * namespacePlacementChanged) in [F, T0) must still be turned into a control event and delivered to
 * the router, otherwise the router does not retarget for that range and may read the wrong shards.
 *
 * The internal 'backfillingStartAtOperationTime' field is normally set only by the router's
 * transparent rebuild. The 'allowClientBackfillingStartAtOperationTime' fail point lets a test set
 * it directly, so the stream scans from an earlier point than its resume point. Each case records a
 * placement change below T0, opens a stream that scans from F, and asserts the router's shard
 * targeter observed the placement control event (via the 'changeStreams.shardTargeting' metrics).
 *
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
 *   uses_end_of_transaction_events,
 *   uses_transactions,
 * ]
 */

import {assertDropCollection} from "jstests/libs/collection_drop_recreate.js";
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {getCollectionNameFromFullNamespace} from "jstests/libs/namespace_utils.js";
import {
    latestCapCommitEntry,
    releaseHungCommit,
    startHungShardedTransaction,
    waitForHungCommit,
} from "jstests/libs/query/change_stream_end_of_transaction_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {
    advanceClusterTime,
    collectUntil,
    collectUntilSentinel,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    kBuiltShardCommandLogId,
    oplogScanStart,
    removeShardFromCluster,
    V2TargeterLogCodes,
    waitForClusterTime,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
import {
    readShardTargetingDelta,
    ServerStatusMetrics,
} from "jstests/libs/query/change_stream_metrics_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

// Skip before starting the cluster in configurations that cannot run this test: implicit v1 change
// streams (the 'showEndOfTransaction' option needs the v2 reader) and multiversion suites (the
// option does not exist on every binary). Whether the feature flag is enabled on all nodes can only
// be checked once the cluster is up; see the 'isEndOfTransactionUsable' check below.
if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("placement change inside an end-of-transaction backfill lookback", function () {
    const dbName = jsTestName();
    const txnDbA = dbName + "_txn_a";
    const txnDbB = dbName + "_txn_b";
    const txnColl = "txn";
    const kCollOrDbPlacementRefreshLogId = V2TargeterLogCodes.kCollOrDbPlacementRefresh;
    const kClusterPlacementRefreshLogId = V2TargeterLogCodes.kClusterPlacementRefresh;
    let st;
    let mongos;
    let shard0;
    let shard1;
    let nextTxnId = 0;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            rs: {nodes: 1, setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1}},
            other: {
                enableBalancer: false,
                configOptions: {
                    setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
                },
            },
        });
        st.stopBalancer();
        mongos = st.s;
        shard0 = st.shard0;
        shard1 = st.shard1;
        // The router logs the commands it builds for data shards at query verbosity 3. The test
        // uses those logs to confirm the shard cursors exist before releasing the hung commit.
        assert.commandWorked(
            mongos.adminCommand({
                setParameter: 1,
                logComponentVerbosity: {query: {verbosity: 3}},
            }),
        );
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbName, primaryShard: shard0.shardName}),
        );
        // The hung transaction helper writes into '<db>.txn' on each shard; both collections must
        // exist before the transaction starts.
        assert.commandWorked(
            mongos.adminCommand({enableSharding: txnDbA, primaryShard: shard0.shardName}),
        );
        assert.commandWorked(
            mongos.adminCommand({enableSharding: txnDbB, primaryShard: shard1.shardName}),
        );
        assert.commandWorked(mongos.getDB(txnDbA).createCollection(txnColl));
        assert.commandWorked(mongos.getDB(txnDbB).createCollection(txnColl));
    });

    after(function () {
        if (st) {
            st.stop();
        }
    });

    // Enables the internal backfill field on the router and every shard for the duration of 'fn'.
    function withBackfillFailPoints(fn) {
        const failPoints = [
            configureFailPoint(mongos, "allowClientBackfillingStartAtOperationTime"),
            configureFailPoint(shard0, "allowClientBackfillingStartAtOperationTime"),
            configureFailPoint(shard1, "allowClientBackfillingStartAtOperationTime"),
        ];
        try {
            fn();
        } finally {
            failPoints.forEach((fp) => fp.off());
        }
    }

    /**
     * Runs a real end-of-transaction backfill. A cross-shard transaction's commit is hung on
     * 'hangShard' while its floor is already recorded on the other shard. 'setup(floor)' performs
     * the DDL after that floor and before t0, so the stream's lookback [floor, t0) contains the
     * placement changes. No test-only backfill field is injected: the router rebuilds from the
     * transaction's real commitTimestamp.
     */
    function withRealisticEotBackfill({
        txnDbA,
        txnDbB,
        coll,
        hangShard,
        cluster,
        watchTarget,
        setup,
        verify,
    }) {
        const otherShard = hangShard === shard0 ? shard1 : shard0;
        let txnThread = null;
        let joined = false;
        try {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    // The fail point's entry count is shared across cases, so also wait for a
                    // commit entry newer than this case to make sure setup runs after the floor.
                    const beforeTxn = currentClusterTime();
                    txnThread = startHungShardedTransaction({
                        mongos,
                        dbA: txnDbA,
                        dbB: txnDbB,
                        coll,
                        id: "txn_" + nextTxnId++,
                        shardToHangHost: hangShard.host,
                    });
                    waitForHungCommit(hangShard);
                    let commitEntry;
                    assert.soon(() => {
                        const entry = latestCapCommitEntry(otherShard, `${txnDbB}.${coll}`);
                        if (timestampCmp(entry.ts, beforeTxn) > 0) {
                            commitEntry = entry;
                            return true;
                        }
                        return false;
                    }, "timed out waiting for the new transaction's commit entry");
                    const floor = commitEntry.o.commitTimestamp;
                    setup(floor);

                    const t0 = waitForClusterTime(mongos.getDB("admin"), st);
                    const streamDb = cluster ? mongos.getDB("admin") : mongos.getDB(txnDbA);
                    withChangeStreamTest(streamDb, (cst) => {
                        const stage = {
                            showEndOfTransaction: "required",
                            startAtOperationTime: t0,
                        };
                        const cursor = cluster
                            ? cst.startWatchingAllChangesForCluster({cursor: {batchSize: 0}}, stage)
                            : cst.startWatchingChanges({
                                  pipeline: [{$changeStream: stage}],
                                  collection: watchTarget,
                              });

                        // The initial aggregate creates the cursor but does not build the shard
                        // cursors. Force a short getMore while the commit is still hung so the
                        // router starts scanning at T0 before the live commit record can be
                        // written. Otherwise the commit can finish first and the router never
                        // needs a lookback, so the placement changes below T0 are never read.
                        const initRes = streamDb.runCommand({
                            getMore: cursor.id,
                            collection: getCollectionNameFromFullNamespace(cursor.ns),
                            batchSize: 1,
                            maxTimeMS: 1000,
                        });
                        assert(
                            initRes.ok || initRes.code === ErrorCodes.MaxTimeMSExpired,
                            "unexpected error while initializing the stream",
                            {initRes},
                        );
                        assert.soon(
                            () => shardCommandsForStreamSince(t0).length > 0,
                            () => ({
                                message:
                                    "the router did not build shard cursors before the commit was released",
                                commands: shardCommandsForStreamSince(t0),
                            }),
                        );

                        releaseHungCommit(hangShard);
                        txnThread.join();
                        joined = true;
                        verify({cst, cursor, t0, floor});
                    });
                },
            );
        } finally {
            releaseHungCommit(hangShard);
            if (txnThread && !joined) {
                txnThread.join();
            }
        }
    }

    function currentClusterTime() {
        return advanceClusterTime(mongos.getDB("admin")).clusterTime;
    }

    // Placement history is initialized lazily on the first historical targeting request. Force it
    // before each case that needs initialized history, so every case can run independently.
    function forcePlacementHistoryInit() {
        // The continuous config stepdown suite can step down the primary between resolving it and
        // issuing the command, so resolve the primary and retry within the same attempt.
        retryOnRetryableError(
            () => {
                const configPrimary = st.configRS.getPrimary();
                const configTime = configPrimary.adminCommand({hello: 1}).$clusterTime.clusterTime;
                assert.commandWorked(
                    configPrimary.adminCommand({
                        _configsvrGetHistoricalPlacement: `${dbName}.init`,
                        at: configTime,
                        ignoreRemovedShards: false,
                        checkIfPointInTimeIsInFuture: false,
                    }),
                );
                assert.gt(
                    mongos.getDB("config").placementHistory.countDocuments({nss: ""}),
                    0,
                    "placement history was not initialized",
                );
            },
            10,
            2000,
            [ErrorCodes.FailedToSatisfyReadPreference],
        );
    }

    // Defines a case that requires placement history to be initialized. The empty-placement case
    // below uses itWhenEndOfTransactionIsUsable directly because it needs an uninitialized cluster.
    function itPlacement(db, name, block) {
        itWhenEndOfTransactionIsUsable(db, name, function () {
            forcePlacementHistoryInit();
            return block.call(this);
        });
    }

    function itPlacementWithoutConfigStepdown(db, name, block) {
        itWhenEndOfTransactionIsUsable(db, name, function () {
            if (TestData.runningWithConfigStepdowns) {
                jsTest.log.info("Skipping test under config stepdowns", {name});
                return;
            }
            forcePlacementHistoryInit();
            return block.call(this);
        });
    }

    // Creates and shards 'collName' so it has a chunk on each shard: the donor (shard0) keeps
    // [MinKey, 0) and [0, MaxKey) is moved to shard1. Both shards remain targeted by a stream on the
    // collection, so the donor's placement notification is read by the lookback scan.
    function shardCollectionAcrossShards(collName) {
        const db = mongos.getDB(dbName);
        assert.commandWorked(db.createCollection(collName));
        assert.commandWorked(
            mongos.adminCommand({shardCollection: `${dbName}.${collName}`, key: {_id: 1}}),
        );
        assert.commandWorked(
            mongos.adminCommand({split: `${dbName}.${collName}`, middle: {_id: 0}}),
        );

        // The collection now exists and has placement history, so a backfill from this point does
        // not query placement for a namespace that did not exist yet.
        const backfillFrom = currentClusterTime();
        assert.commandWorked(
            mongos.adminCommand({
                moveChunk: `${dbName}.${collName}`,
                find: {_id: 1},
                to: shard1.shardName,
                _waitForDelete: true,
            }),
        );
        return {backfillFrom};
    }

    // Sets up 'collName' in 'targetDbName' so that shard1 holds a chunk only inside the lookback:
    // create and shard the collection, then move a chunk to shard1 and back. 'floor' is the real
    // transaction commit floor, so all of this DDL runs after it. 'resetPrimary' must be false when
    // the transaction participates in 'targetDbName', to avoid a movePrimary on the same database.
    function setupIntermediatePlacement(
        collName,
        floor,
        {targetDbName = dbName, resetPrimary = true} = {},
    ) {
        if (resetPrimary) {
            assert.commandWorked(
                mongos.adminCommand({movePrimary: targetDbName, to: shard0.shardName}),
            );
        }
        const db = mongos.getDB(targetDbName);
        assert.commandWorked(db.createCollection(collName));
        assert.commandWorked(
            mongos.adminCommand({shardCollection: `${targetDbName}.${collName}`, key: {_id: 1}}),
        );
        assert.commandWorked(
            mongos.adminCommand({split: `${targetDbName}.${collName}`, middle: {_id: 0}}),
        );
        assert.lt(
            0,
            timestampCmp(currentClusterTime(), floor),
            "the setup DDL must follow the commit floor",
        );
        for (const to of [shard1.shardName, shard0.shardName]) {
            assert.commandWorked(
                mongos.adminCommand({
                    moveChunk: `${targetDbName}.${collName}`,
                    find: {_id: 1},
                    to,
                    _waitForDelete: true,
                }),
            );
        }
    }

    // Converts a timestamp serialized in the router's command log to a 'Timestamp'.
    function toTimestamp(extended) {
        return Timestamp(extended.$timestamp.t, extended.$timestamp.i);
    }

    // Returns the data shard commands built for the stream whose resume point is 't0'. Matching on
    // the resume token instead of a log offset is robust to the router's in-memory log ring
    // wrapping.
    function shardCommandsForStreamSince(t0) {
        return checkLog
            .getGlobalLog(mongos)
            .map((line) => {
                try {
                    return JSON.parse(line);
                } catch (e) {
                    return null;
                }
            })
            .filter((entry) => {
                if (entry === null || entry.id !== kBuiltShardCommandLogId) {
                    return false;
                }
                const transformStage = entry.attr.cmdObj.pipeline.find(
                    (stage) => stage.$_internalChangeStreamTransform,
                );
                const startAfter =
                    transformStage && transformStage.$_internalChangeStreamTransform.startAfter;
                return (
                    startAfter && timestampCmp(decodeResumeToken(startAfter).clusterTime, t0) === 0
                );
            })
            .map((entry) => entry.attr);
    }

    // Reads the per-type placement control-event counters the router's shard targeter has recorded.
    function readControlEventCounters() {
        const stMetrics =
            (ServerStatusMetrics.getSsMetrics(mongos.getDB(dbName)).changeStreams || {})
                .shardTargeting || {};
        return stMetrics.controlEvents || {};
    }

    // Reads the placement-refresh log entries of a targeter emitted for control events in the
    // interval (from, to). Matching on 'atClusterTime' rather than a log offset is robust to the
    // router's in-memory log ring wrapping. 'logId' is kCollOrDbPlacementRefreshLogId for
    // collection/database targeters and kClusterPlacementRefreshLogId for the whole-cluster one.
    function placementRefreshAttrsBetween(logId, from, to) {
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
                    entry.id === logId &&
                    timestampCmp(toTimestamp(entry.attr.atClusterTime), from) > 0 &&
                    timestampCmp(toTimestamp(entry.attr.atClusterTime), to) < 0,
            )
            .map((entry) => entry.attr);
    }

    // Opens a stream on 'watchTarget' (a collection name, or '1' for a database scope) at T0. With
    // 'backfill' the stream scans from before T0, so a placement change below T0 is read; the stream
    // is driven until the targeter handles a control event (or the deadline). Without 'backfill' the
    // stream scans from T0, so the placement change below T0 is not read; the stream is driven until
    // a sentinel inserted after T0 is observed. Returns the per-type control-event counter deltas
    // observed on the router.
    function driveStreamAndReadControlEvents(
        watchTarget,
        {backfill, backfillFrom, eventType, cluster = false},
    ) {
        const db = mongos.getDB(dbName);
        // Use a cluster-wide time instead of the highest per-shard oplog tail. Shard clocks can be
        // skewed, so a tail from one shard may be later than a subsequent write on another shard and
        // cause that write to be suppressed as being below the stream's resume point.
        const t0 = currentClusterTime();
        const streamStage = {startAtOperationTime: t0};
        if (backfill) {
            assert.lt(
                timestampCmp(backfillFrom, t0),
                0,
                "the backfill floor must precede the resume point",
                {backfillFrom, t0},
            );
            streamStage.backfillingStartAtOperationTime = backfillFrom;
        }

        const before = readControlEventCounters();
        const streamDb = cluster ? mongos.getDB("admin") : db;
        withChangeStreamTest(streamDb, (cst) => {
            const cursor = cluster
                ? cst.startWatchingAllChangesForCluster({cursor: {batchSize: 0}}, streamStage)
                : cst.startWatchingChanges({
                      pipeline: [{$changeStream: streamStage}],
                      collection: watchTarget,
                  });

            if (backfill) {
                assert.soon(() => {
                    cst.getNextBatch(cursor, 100);
                    return (
                        (readControlEventCounters()[eventType] || 0) > (before[eventType] || 0) ||
                        cursor.id == 0
                    );
                }, `the targeter did not handle a ${eventType} control event in the lookback range`);
            } else {
                const sentinelId = "sentinel";
                assert.commandWorked(db.getCollection(watchTarget).insertOne({_id: sentinelId}));
                collectUntilSentinel(cst, cursor, watchTarget, sentinelId);
            }
        });

        const after = readControlEventCounters();
        const delta = {};
        for (const key of new Set([...Object.keys(before), ...Object.keys(after)])) {
            delta[key] = (after[key] || 0) - (before[key] || 0);
        }
        return delta;
    }

    itPlacement(
        () => mongos.getDB(dbName),
        "continues streaming through whole-cluster placement changes inside the lookback",
        function () {
            const freshDb = dbName + "_fresh";
            const db = mongos.getDB(freshDb);
            const collName = "coll";
            const sentinelId = "sentinel";

            try {
                const beforeMoveChunk = readControlEventCounters().moveChunk || 0;
                ServerStatusMetrics.withServerStatusMetrics(mongos.getDB("admin"), () => {
                    withRealisticEotBackfill({
                        txnDbA,
                        txnDbB,
                        coll: txnColl,
                        hangShard: shard0,
                        cluster: true,
                        setup() {
                            assert.commandWorked(
                                mongos.adminCommand({
                                    enableSharding: freshDb,
                                    primaryShard: shard0.shardName,
                                }),
                            );
                            assert.commandWorked(db.createCollection(collName));
                            assert.commandWorked(
                                mongos.adminCommand({
                                    shardCollection: `${freshDb}.${collName}`,
                                    key: {_id: 1},
                                }),
                            );
                            assert.commandWorked(
                                mongos.adminCommand({
                                    split: `${freshDb}.${collName}`,
                                    middle: {_id: 0},
                                }),
                            );
                            for (const to of [shard1.shardName, shard0.shardName]) {
                                assert.commandWorked(
                                    mongos.adminCommand({
                                        moveChunk: `${freshDb}.${collName}`,
                                        find: {_id: 1},
                                        to,
                                        _waitForDelete: true,
                                    }),
                                );
                            }
                        },
                        verify({cst, cursor}) {
                            assert.commandWorked(
                                db.getCollection(collName).insertOne({_id: sentinelId}),
                            );
                            const events = collectUntilSentinel(cst, cursor, collName, sentinelId);
                            const eotEvents = events.filter(
                                (event) => event.operationType === "endOfTransaction",
                            );
                            assert.gte(
                                eotEvents.length,
                                1,
                                "the endOfTransaction event was not delivered through the lookback",
                                {events},
                            );
                        },
                    });
                });

                assert.soon(
                    () => (readControlEventCounters().moveChunk || 0) - beforeMoveChunk >= 2,
                    () => ({
                        message: "the targeter did not observe both moveChunk control events",
                        beforeMoveChunk,
                        controlEvents: readControlEventCounters(),
                    }),
                );
            } finally {
                assert.commandWorked(db.dropDatabase());
            }
        },
    );

    itPlacement(
        () => mongos.getDB(dbName),
        "delivers a moveChunk control event inside the lookback range",
        function () {
            // Synthetic: the floor is injected by the test-only
            // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT
            // commitTimestamp; DDL in the lookback may not be reachable under real transaction locks.
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const {backfillFrom} = shardCollectionAcrossShards("coll_move_chunk");
                    withBackfillFailPoints(() => {
                        const delta = driveStreamAndReadControlEvents("coll_move_chunk", {
                            backfill: true,
                            backfillFrom,
                            eventType: "moveChunk",
                        });
                        assert.gte(
                            delta.moveChunk || 0,
                            1,
                            "the router did not observe the moveChunk control event in the lookback range",
                            {delta},
                        );
                    });
                },
            );
        },
    );

    itPlacement(
        () => mongos.getDB(dbName),
        "delivers a movePrimary control event inside the lookback range",
        function () {
            // Synthetic: the floor is injected by the test-only
            // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT
            // commitTimestamp; DDL in the lookback may not be reachable under real transaction locks.
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    // Keep a sharded collection on both shards so the database-scoped stream targets
                    // the old primary (shard0) too, where the movePrimary notification is written.
                    const {backfillFrom} = shardCollectionAcrossShards("coll_move_primary");
                    assert.commandWorked(
                        mongos.adminCommand({movePrimary: dbName, to: shard1.shardName}),
                    );
                    withBackfillFailPoints(() => {
                        // '1' watches all collections in the database.
                        const delta = driveStreamAndReadControlEvents(1, {
                            backfill: true,
                            backfillFrom,
                            eventType: "movePrimary",
                        });
                        assert.gte(
                            delta.movePrimary || 0,
                            1,
                            "the router did not observe the movePrimary control event in the lookback range",
                            {delta},
                        );
                    });
                },
            );
        },
    );

    itPlacement(
        () => mongos.getDB(dbName),
        "follows a movePrimary placement change below the resume point for a database-scoped stream",
        function () {
            // Synthetic: the floor is injected by the test-only
            // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT
            // commitTimestamp; DDL in the lookback may not be reachable under real transaction locks.
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const collName = "coll_db_primary_change";
                    const db = mongos.getDB(dbName);

                    // Start from a known primary so this case does not depend on other cases.
                    assert.commandWorked(
                        mongos.adminCommand({movePrimary: dbName, to: shard0.shardName}),
                    );
                    shardCollectionAcrossShards(collName);

                    // Capture F after the collection is fully set up, then move the primary below
                    // T0. The database-scoped targeter must query the placement at the event time
                    // so that it retargets to the new primary during the lookback.
                    const backfillFrom = currentClusterTime();
                    assert.commandWorked(
                        mongos.adminCommand({movePrimary: dbName, to: shard1.shardName}),
                    );

                    const t0 = currentClusterTime();

                    const metricsDelta = ServerStatusMetrics.withServerStatusMetrics(
                        mongos.getDB(dbName),
                        () => {
                            withBackfillFailPoints(() => {
                                withChangeStreamTest(db, (cst) => {
                                    const cursor = cst.startWatchingChanges({
                                        pipeline: [
                                            {
                                                $changeStream: {
                                                    startAtOperationTime: t0,
                                                    backfillingStartAtOperationTime: backfillFrom,
                                                },
                                            },
                                        ],
                                        collection: 1,
                                    });

                                    // Post-resume writes on both shards. The shard key routes
                                    // negative ids to shard0 and non-negative ids to shard1.
                                    const shard0Id = -1;
                                    const shard1Id = 1;
                                    assert.commandWorked(
                                        db.getCollection(collName).insertOne({_id: shard0Id}),
                                    );
                                    assert.commandWorked(
                                        db.getCollection(collName).insertOne({_id: shard1Id}),
                                    );

                                    const seen = new Set();
                                    const events = collectUntil(
                                        cst,
                                        cursor,
                                        (event) => {
                                            if (
                                                event.operationType === "insert" &&
                                                event.ns &&
                                                event.ns.coll === collName
                                            ) {
                                                if (
                                                    bsonWoCompare(
                                                        event.documentKey._id,
                                                        shard0Id,
                                                    ) === 0
                                                ) {
                                                    seen.add("shard0");
                                                }
                                                if (
                                                    bsonWoCompare(
                                                        event.documentKey._id,
                                                        shard1Id,
                                                    ) === 0
                                                ) {
                                                    seen.add("shard1");
                                                }
                                            }
                                            return seen.size === 2;
                                        },
                                        {
                                            msg: "did not observe post-resume writes from both shards",
                                        },
                                    );
                                    assert.eq(
                                        2,
                                        seen.size,
                                        "the database-scoped stream did not follow both shards " +
                                            "after the placement change",
                                        {events, seen: [...seen]},
                                    );
                                });
                            });
                        },
                    );

                    const targeting = readShardTargetingDelta(metricsDelta);
                    const dbScope = targeting.targeterScope.database || {};
                    assert.gte(
                        targeting.controlEvents.movePrimary || 0,
                        1,
                        "the database-scoped targeter did not handle the movePrimary control event",
                        {targeting},
                    );
                    assert.gte(
                        dbScope.dbPresent || 0,
                        1,
                        "the database-scoped targeter did not install a db-present handler",
                        {targeting},
                    );
                    assert.eq(
                        0,
                        dbScope.dbAbsent || 0,
                        "the database-scoped targeter switched to db-absent after the placement change",
                        {targeting},
                    );
                },
            );
        },
    );

    itPlacement(
        () => mongos.getDB(dbName),
        "retargets a database-scoped stream to a shard holding data only inside the lookback",
        function () {
            assert.commandWorked(
                mongos.adminCommand({
                    setParameter: 1,
                    logComponentVerbosity: {query: {verbosity: 3}},
                }),
            );
            const collName = "coll_db_intermediate_shard";
            const db = mongos.getDB(dbName);
            // The transaction participates in this database, so its primary is fixed before the
            // transaction starts rather than by a movePrimary during the lookback setup.
            assert.commandWorked(mongos.adminCommand({movePrimary: dbName, to: shard0.shardName}));
            if (!db.getCollectionNames().includes(txnColl)) {
                assert.commandWorked(db.createCollection(txnColl));
            }

            withRealisticEotBackfill({
                txnDbA: dbName,
                txnDbB,
                coll: txnColl,
                hangShard: shard0,
                cluster: false,
                watchTarget: 1,
                setup(floor) {
                    setupIntermediatePlacement(collName, floor, {resetPrimary: false});
                },
                verify({cst, cursor, t0, floor}) {
                    assert.commandWorked(db.getCollection(collName).insertOne({_id: "sentinel"}));
                    collectUntilSentinel(cst, cursor, collName, "sentinel");

                    assert.soon(
                        () =>
                            placementRefreshAttrsBetween(
                                kCollOrDbPlacementRefreshLogId,
                                floor,
                                t0,
                            ).some((attr) => attr.shards.includes(shard1.shardName)),
                        () => ({
                            message:
                                "the database-scoped stream did not target the shard that held data only inside the lookback",
                            refreshes: placementRefreshAttrsBetween(
                                kCollOrDbPlacementRefreshLogId,
                                floor,
                                t0,
                            ),
                        }),
                    );
                },
            });
        },
    );

    itPlacement(
        () => mongos.getDB(dbName),
        "retargets a whole-cluster stream to a shard holding data only inside the lookback",
        function () {
            assert.commandWorked(
                mongos.adminCommand({
                    setParameter: 1,
                    logComponentVerbosity: {query: {verbosity: 3}},
                }),
            );
            const collName = "coll_cluster_intermediate_shard";
            const db = mongos.getDB(dbName);

            withRealisticEotBackfill({
                txnDbA,
                txnDbB,
                coll: txnColl,
                hangShard: shard0,
                cluster: true,
                setup(floor) {
                    setupIntermediatePlacement(collName, floor);
                },
                verify({cst, cursor, t0, floor}) {
                    assert.commandWorked(db.getCollection(collName).insertOne({_id: "sentinel"}));
                    collectUntilSentinel(cst, cursor, collName, "sentinel");

                    assert.soon(
                        () =>
                            placementRefreshAttrsBetween(
                                kClusterPlacementRefreshLogId,
                                floor,
                                t0,
                            ).some((attr) => attr.shards.includes(shard1.shardName)),
                        () => ({
                            message:
                                "the whole-cluster stream did not target the shard that held data only inside the lookback",
                            refreshes: placementRefreshAttrsBetween(
                                kClusterPlacementRefreshLogId,
                                floor,
                                t0,
                            ),
                        }),
                    );
                },
            });
        },
    );

    itPlacement(
        () => mongos.getDB(dbName),
        "keeps the config server cursor when a database is dropped before the resume point and recreated after it",
        function () {
            // Synthetic: the floor is injected by the test-only
            // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT
            // commitTimestamp; DDL in the lookback may not be reachable under real transaction locks.
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const recreateDbName = dbName + "_recreated";
                    const db = mongos.getDB(recreateDbName);
                    const collName = "coll_after_recreate";
                    const docId = "after-recreate";
                    try {
                        // Capture F before the watched database first exists, then create and drop
                        // it before T0. The stream must wait on the config server because the
                        // database is absent at T0, even though it existed earlier.
                        const backfillFrom = currentClusterTime();
                        assert.commandWorked(
                            mongos.adminCommand({
                                enableSharding: recreateDbName,
                                primaryShard: shard0.shardName,
                            }),
                        );
                        assert.commandWorked(db.dropDatabase());

                        const t0 = currentClusterTime();

                        const metricsDelta = ServerStatusMetrics.withServerStatusMetrics(
                            mongos.getDB(dbName),
                            () => {
                                withBackfillFailPoints(() => {
                                    withChangeStreamTest(db, (cst) => {
                                        const cursor = cst.startWatchingChanges({
                                            pipeline: [
                                                {
                                                    $changeStream: {
                                                        startAtOperationTime: t0,
                                                        backfillingStartAtOperationTime:
                                                            backfillFrom,
                                                    },
                                                },
                                            ],
                                            collection: 1,
                                        });

                                        // Recreate the database on the other shard after T0. The
                                        // config server cursor must still be open to deliver this
                                        // creation event and open data shard cursors for it.
                                        assert.commandWorked(
                                            mongos.adminCommand({
                                                enableSharding: recreateDbName,
                                                primaryShard: shard1.shardName,
                                            }),
                                        );
                                        assert.commandWorked(db.createCollection(collName));
                                        assert.commandWorked(
                                            db.getCollection(collName).insertOne({_id: docId}),
                                        );

                                        const events = collectUntil(
                                            cst,
                                            cursor,
                                            (event) =>
                                                event.operationType === "insert" &&
                                                event.ns &&
                                                event.ns.db === recreateDbName &&
                                                event.ns.coll === collName &&
                                                event.documentKey &&
                                                bsonWoCompare(event.documentKey._id, docId) === 0,
                                            {
                                                msg: "did not observe the write after database recreation",
                                            },
                                        );
                                        assert.eq(
                                            1,
                                            events.length,
                                            "unexpected events while waiting for the write after database recreation",
                                            {events},
                                        );
                                    });
                                });
                            },
                        );

                        const targeting = readShardTargetingDelta(metricsDelta);
                        const dbScope = targeting.targeterScope.database || {};
                        assert.gte(
                            targeting.controlEvents.databaseCreated || 0,
                            1,
                            "the targeter did not handle the database creation control event after recreation",
                            {targeting},
                        );
                        assert.gte(
                            dbScope.dbAbsent || 0,
                            1,
                            "the targeter did not start in the db-absent state",
                            {targeting},
                        );
                        assert.gte(
                            dbScope.dbPresent || 0,
                            1,
                            "the targeter did not install a db-present handler after recreation",
                            {targeting},
                        );
                    } finally {
                        assert.commandWorked(db.dropDatabase());
                    }
                },
            );
        },
    );

    itPlacement(
        () => mongos.getDB(dbName),
        "still observes a database recreated after a lookback move and drop",
        function () {
            // Synthetic: the floor is injected by the test-only
            // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT
            // commitTimestamp; DDL in the lookback may not be reachable under real transaction locks.
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const movedDbName = dbName + "_moved_dropped";
                    const db = mongos.getDB(movedDbName);
                    const collName = "coll";
                    const docId = "after-recreate";
                    try {
                        assert.commandWorked(
                            mongos.adminCommand({
                                enableSharding: movedDbName,
                                primaryShard: shard0.shardName,
                            }),
                        );
                        assert.commandWorked(db.createCollection(collName));
                        assert.commandWorked(
                            mongos.adminCommand({
                                shardCollection: `${movedDbName}.${collName}`,
                                key: {_id: 1},
                            }),
                        );
                        assert.commandWorked(
                            mongos.adminCommand({
                                split: `${movedDbName}.${collName}`,
                                middle: {_id: 0},
                            }),
                        );

                        // The move retargets the lookback to shard1, then the drop produces an empty
                        // placement event before T0. The stream must still see the recreation after
                        // T0 on the new primary.
                        const backfillFrom = currentClusterTime();
                        assert.commandWorked(
                            mongos.adminCommand({
                                moveChunk: `${movedDbName}.${collName}`,
                                find: {_id: 1},
                                to: shard1.shardName,
                                _waitForDelete: true,
                            }),
                        );
                        assert.commandWorked(db.dropDatabase());

                        const t0 = currentClusterTime();
                        const metricsDelta = ServerStatusMetrics.withServerStatusMetrics(
                            mongos.getDB(movedDbName),
                            () => {
                                withBackfillFailPoints(() => {
                                    withChangeStreamTest(db, (cst) => {
                                        const cursor = cst.startWatchingChanges({
                                            pipeline: [
                                                {
                                                    $changeStream: {
                                                        startAtOperationTime: t0,
                                                        backfillingStartAtOperationTime:
                                                            backfillFrom,
                                                    },
                                                },
                                            ],
                                            collection: 1,
                                        });

                                        assert.commandWorked(
                                            mongos.adminCommand({
                                                enableSharding: movedDbName,
                                                primaryShard: shard1.shardName,
                                            }),
                                        );
                                        assert.commandWorked(db.createCollection(collName));
                                        assert.commandWorked(
                                            db.getCollection(collName).insertOne({_id: docId}),
                                        );

                                        const events = collectUntil(
                                            cst,
                                            cursor,
                                            (event) =>
                                                event.operationType === "insert" &&
                                                event.ns &&
                                                event.ns.db === movedDbName &&
                                                event.ns.coll === collName &&
                                                event.documentKey &&
                                                bsonWoCompare(event.documentKey._id, docId) === 0,
                                            {
                                                msg: "did not observe the write after the lookback move and drop",
                                            },
                                        );
                                        assert.eq(
                                            1,
                                            events.length,
                                            "unexpected events after database recreation",
                                            {events},
                                        );
                                    });
                                });
                            },
                        );

                        const targeting = readShardTargetingDelta(metricsDelta);
                        const dbScope = targeting.targeterScope.database || {};
                        assert.gte(
                            targeting.controlEvents.databaseCreated || 0,
                            1,
                            "the targeter did not observe the recreation",
                            {targeting},
                        );
                        assert.gte(
                            dbScope.dbAbsent || 0,
                            1,
                            "the targeter did not start in the db-absent state after the drop",
                            {targeting},
                        );
                        assert.gte(
                            dbScope.dbPresent || 0,
                            1,
                            "the targeter did not install a db-present handler after recreation",
                            {targeting},
                        );
                    } finally {
                        assert.commandWorked(db.dropDatabase());
                    }
                },
            );
        },
    );

    itPlacement(
        () => mongos.getDB(dbName),
        "keeps targeting a collection that is dropped inside the lookback and recreated before the resume point",
        function () {
            // Synthetic: the floor is injected by the test-only
            // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT
            // commitTimestamp; DDL in the lookback may not be reachable under real transaction locks.
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const collName = "coll_drop_recreate_below_resume";
                    const db = mongos.getDB(dbName);
                    const {backfillFrom} = shardCollectionAcrossShards(collName);

                    // Dropping the collection emits a namespacePlacementChanged control event
                    // whose event-time placement is empty. The targeter must ignore that event
                    // instead of closing its data shard cursors.
                    assertDropCollection(db, collName);

                    // Recreate before T0 so the resume-point placement is authoritative again.
                    shardCollectionAcrossShards(collName);
                    const t0 = currentClusterTime();

                    const metricsDelta = ServerStatusMetrics.withServerStatusMetrics(
                        mongos.getDB(dbName),
                        () => {
                            withBackfillFailPoints(() => {
                                withChangeStreamTest(db, (cst) => {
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
                                    const sentinelId = "sentinel";
                                    assert.commandWorked(
                                        db.getCollection(collName).insertOne({_id: sentinelId}),
                                    );
                                    collectUntilSentinel(cst, cursor, collName, sentinelId);
                                });
                            });
                        },
                    );

                    const targeting = readShardTargetingDelta(metricsDelta);
                    const collScope = targeting.targeterScope.collection || {};
                    assert.gte(
                        targeting.controlEvents.namespacePlacementChanged || 0,
                        1,
                        "the targeter did not observe the drop's placement change in the lookback",
                        {targeting},
                    );
                    assert.eq(
                        0,
                        collScope.dbAbsent || 0,
                        "an empty below-resume placement must not switch to db-absent",
                        {targeting},
                    );
                    assert.gte(
                        collScope.dbPresent || 0,
                        1,
                        "the targeter did not install a db-present handler",
                        {targeting},
                    );
                },
            );
        },
    );

    itPlacement(
        () => mongos.getDB(dbName),
        "delivers a namespacePlacementChanged control event inside the lookback range",
        function () {
            const collName = "coll_ns_placement";
            const db = mongos.getDB(dbName);
            const sentinelId = "sentinel";
            const before = readControlEventCounters();

            withRealisticEotBackfill({
                txnDbA,
                txnDbB,
                coll: txnColl,
                hangShard: shard0,
                cluster: true,
                setup() {
                    // Sharding and moving chunks generate namespacePlacementChanged notifications
                    // after the commit floor and before t0, so the lookback must observe them.
                    shardCollectionAcrossShards(collName);
                },
                verify({cst, cursor}) {
                    assert.commandWorked(db.getCollection(collName).insertOne({_id: sentinelId}));
                    collectUntilSentinel(cst, cursor, collName, sentinelId);
                    // The placement control events are handled on later getMores, after the
                    // post-resume sentinel has already been delivered.
                    assert.soon(() => {
                        cst.getNextBatch(cursor, 100);
                        const delta = readControlEventCounters();
                        return (
                            (delta.namespacePlacementChanged || 0) -
                                (before.namespacePlacementChanged || 0) >=
                                1 || cursor.id == 0
                        );
                    }, "the router did not observe the namespacePlacementChanged control event in the lookback range");
                    const delta = readControlEventCounters();
                    assert.gte(
                        (delta.namespacePlacementChanged || 0) -
                            (before.namespacePlacementChanged || 0),
                        1,
                        "the router did not observe the namespacePlacementChanged control event in the lookback range",
                        {delta},
                    );
                },
            });
        },
    );

    itPlacement(
        () => mongos.getDB(dbName),
        "delivers a movePrimary control event from the lookback range without stalling",
        function () {
            // Synthetic: the floor is injected by the test-only
            // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT
            // commitTimestamp; DDL in the lookback may not be reachable under real transaction locks.
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const collName = "coll_primary_change_below_resume";
                    const db = mongos.getDB(dbName);

                    // Place the collection on both shards before F, then move the primary below T0.
                    // The collection placement at the movePrimary event's time is non-empty and
                    // includes the old primary, so the lookback reads its notification and the
                    // stream keeps making progress towards the post-resume sentinel.
                    assert.commandWorked(
                        mongos.adminCommand({movePrimary: dbName, to: shard0.shardName}),
                    );
                    const {backfillFrom} = shardCollectionAcrossShards(collName);
                    assert.commandWorked(
                        mongos.adminCommand({movePrimary: dbName, to: shard1.shardName}),
                    );

                    const t0 = currentClusterTime();
                    const before = readControlEventCounters();

                    withBackfillFailPoints(() => {
                        withChangeStreamTest(db, (cst) => {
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

                            const sentinelId = "sentinel";
                            assert.commandWorked(
                                db.getCollection(collName).insertOne({_id: sentinelId}),
                            );
                            collectUntilSentinel(cst, cursor, collName, sentinelId);
                        });
                    });

                    assert.gte(
                        (readControlEventCounters().movePrimary || 0) - (before.movePrimary || 0),
                        1,
                        "the lookback did not deliver the movePrimary control event",
                    );
                },
            );
        },
    );

    itPlacement(
        () => mongos.getDB(dbName),
        "does not deliver a placement control event when the stream does not scan before its resume point",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    shardCollectionAcrossShards("coll_no_backfill");
                    // No backfill floor: the stream scans from T0, which is after the moveChunk, so
                    // the placement event is not read.
                    const delta = driveStreamAndReadControlEvents("coll_no_backfill", {
                        backfill: false,
                        eventType: "moveChunk",
                    });
                    assert.eq(
                        delta.moveChunk || 0,
                        0,
                        "the router observed a moveChunk control event without a lookback scan",
                        {delta},
                    );
                },
            );
        },
    );

    itPlacement(
        () => mongos.getDB(dbName),
        "opens a new shard cursor below the resume point when the lookback re-adds a shard",
        function () {
            // Synthetic: the floor is injected by the test-only
            // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT
            // commitTimestamp; DDL in the lookback may not be reachable under real transaction locks.
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    // The router logs the command it builds for each data shard ("Built pipeline
                    // command for data shard") at query verbosity 3; this case reads those logs to
                    // check the scan start and the suppression token of the cursor opened below the
                    // resume point.
                    assert.commandWorked(
                        mongos.adminCommand({
                            setParameter: 1,
                            logComponentVerbosity: {query: {verbosity: 3}},
                        }),
                    );

                    // Shard the collection so it initially has a chunk on each shard. A kickback
                    // moves shard1's only chunk to shard0 and a following moveChunk moves it back to
                    // shard1, both below T0. The lookback therefore closes shard1's cursor and
                    // re-opens it below the resume point.
                    const collName = "coll_new_shard_below_resume";
                    const db = mongos.getDB(dbName);
                    assert.commandWorked(db.createCollection(collName));
                    assert.commandWorked(
                        mongos.adminCommand({
                            shardCollection: `${dbName}.${collName}`,
                            key: {_id: 1},
                        }),
                    );
                    assert.commandWorked(
                        mongos.adminCommand({split: `${dbName}.${collName}`, middle: {_id: 0}}),
                    );

                    // The collection has placement history before F, so every moveChunk below T0
                    // is observed with a non-empty event-time placement.
                    const backfillFrom = currentClusterTime();
                    assert.commandWorked(
                        mongos.adminCommand({
                            moveChunk: `${dbName}.${collName}`,
                            find: {_id: 1},
                            to: shard1.shardName,
                            _waitForDelete: true,
                        }),
                    );
                    assert.commandWorked(
                        mongos.adminCommand({
                            moveChunk: `${dbName}.${collName}`,
                            find: {_id: 1},
                            to: shard0.shardName,
                            _waitForDelete: true,
                        }),
                    );
                    assert.commandWorked(
                        mongos.adminCommand({
                            moveChunk: `${dbName}.${collName}`,
                            find: {_id: 1},
                            to: shard1.shardName,
                            _waitForDelete: true,
                        }),
                    );

                    // A cluster-wide resume point keeps the sentinel insert strictly above T0 on
                    // every shard, even when the shards' oplog clocks are skewed.
                    const t0 = currentClusterTime();

                    withBackfillFailPoints(() => {
                        withChangeStreamTest(db, (cst) => {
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

                            // Deliver a post-resume sentinel. Reaching it proves the re-opened
                            // cursor does not repeatedly retarget: a cursor that scanned from the
                            // stream's backfill floor instead of its own open time would re-read the
                            // control events that drove the retarget and loop.
                            const sentinelId = "sentinel";
                            assert.commandWorked(
                                db.getCollection(collName).insertOne({_id: sentinelId}),
                            );
                            collectUntilSentinel(cst, cursor, collName, sentinelId);

                            const belowResume = shardCommandsForStreamSince(t0).filter((attr) => {
                                const scanStart = oplogScanStart(attr);
                                return (
                                    timestampCmp(scanStart, backfillFrom) > 0 &&
                                    timestampCmp(scanStart, t0) < 0
                                );
                            });
                            assert.gt(
                                belowResume.length,
                                0,
                                "the router did not open a data shard cursor below the resume point",
                            );
                            for (const attr of belowResume) {
                                // The new cursor scans from its own open time, not from the
                                // stream's backfill floor.
                                assert.eq(
                                    oplogScanStart(attr),
                                    toTimestamp(attr.atClusterTime),
                                    "a cursor opened below the resume point must use its open time " +
                                        "as the backfill floor",
                                    {attr, backfillFrom, t0},
                                );
                                // The new cursor keeps the stream's resume token as the suppression
                                // point, so ordinary events before the resume point stay suppressed.
                                // The shard command is desugared: the '$changeStream' stage is
                                // lowered to internal stages and the suppression token is carried by
                                // the transform stage as 'startAfter' (mirrored by the
                                // check-resumability stage's 'resumeToken').
                                const transformStage = attr.cmdObj.pipeline.find(
                                    (stage) => stage.$_internalChangeStreamTransform,
                                );
                                assert(
                                    transformStage !== undefined,
                                    "the shard command must carry a transform stage",
                                    {attr},
                                );
                                const startAfter =
                                    transformStage.$_internalChangeStreamTransform.startAfter;
                                assert(
                                    startAfter !== undefined,
                                    "a cursor opened below the resume point must keep a suppression token",
                                    {attr},
                                );
                                assert.eq(
                                    decodeResumeToken(startAfter).clusterTime,
                                    t0,
                                    "the suppression token must be the stream's resume point",
                                    {attr, t0},
                                );
                            }
                        });
                    });
                },
            );
        },
    );

    itPlacement(
        () => mongos.getDB(dbName),
        "reads the lookback window of a shard that no longer holds data at the resume point",
        function () {
            // Synthetic: the floor is injected by the test-only
            // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT
            // commitTimestamp; DDL in the lookback may not be reachable under real transaction locks.
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    assert.commandWorked(
                        mongos.adminCommand({
                            setParameter: 1,
                            logComponentVerbosity: {query: {verbosity: 3}},
                        }),
                    );

                    // Shard the collection so shard1 holds [0, MaxKey). A kickback moves shard1's
                    // only chunk back to shard0 and is NOT undone, so at T0 shard1 no longer holds a
                    // chunk of the watched collection. A whole-cluster stream must still read
                    // shard1's window [T+1, T0): the event-time placement keeps shard1, because the
                    // whole-cluster placement is the union of the shards that hold any data and
                    // shard1 still holds other data.
                    const collName = "coll_drained_shard_below_resume";
                    const db = mongos.getDB(dbName);
                    const {backfillFrom} = shardCollectionAcrossShards(collName);

                    // Keep unrelated data on shard1 so the whole-cluster event-time placement
                    // still contains shard1 after the watched collection is moved off it below.
                    const dbB = dbName + "_b";
                    assert.commandWorked(
                        mongos.adminCommand({enableSharding: dbB, primaryShard: shard1.shardName}),
                    );
                    assert.commandWorked(
                        mongos.getDB(dbB).getCollection("keep").insertOne({_id: 0}),
                    );

                    assert.commandWorked(
                        mongos.adminCommand({
                            moveChunk: `${dbName}.${collName}`,
                            find: {_id: 1},
                            to: shard0.shardName,
                            _waitForDelete: true,
                        }),
                    );

                    const t0 = currentClusterTime();

                    withBackfillFailPoints(() => {
                        withChangeStreamTest(mongos.getDB("admin"), (cst) => {
                            const cursor = cst.startWatchingAllChangesForCluster(
                                {cursor: {batchSize: 0}},
                                {
                                    startAtOperationTime: t0,
                                    backfillingStartAtOperationTime: backfillFrom,
                                },
                            );

                            const sentinelId = "sentinel";
                            assert.commandWorked(
                                db.getCollection(collName).insertOne({_id: sentinelId}),
                            );
                            collectUntilSentinel(cst, cursor, collName, sentinelId);

                            // The whole-cluster placement is the union of the shards that hold any
                            // data. Moving the watched collection off shard1 does not remove shard1
                            // from it, so the lookback keeps reading shard1's window.
                            const refreshAttrs = placementRefreshAttrsBetween(
                                kClusterPlacementRefreshLogId,
                                backfillFrom,
                                t0,
                            );
                            assert.gt(
                                refreshAttrs.length,
                                0,
                                "the router did not handle a placement refresh below the resume point",
                                {refreshAttrs},
                            );
                            for (const attr of refreshAttrs) {
                                for (const shard of [shard0.shardName, shard1.shardName]) {
                                    assert(
                                        attr.shards.includes(shard),
                                        "the event-time placement must keep a shard that still " +
                                            "holds data outside the watched collection",
                                        {attr, shard},
                                    );
                                }
                            }
                        });
                    });
                },
            );
        },
    );

    itPlacementWithoutConfigStepdown(
        () => mongos.getDB(dbName),
        "does not read the lookback window of a shard removed below the resume point",
        function () {
            // Synthetic: the floor is injected by the test-only
            // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT
            // commitTimestamp; DDL in the lookback may not be reachable under real transaction locks.
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    assert.commandWorked(
                        mongos.adminCommand({
                            setParameter: 1,
                            logComponentVerbosity: {query: {verbosity: 3}},
                        }),
                    );

                    // Drop the disposable databases from earlier cases so shard1 has no unrelated
                    // data to drain during removeShard.
                    for (const name of [
                        dbName,
                        dbName + "_fresh",
                        dbName + "_recreated",
                        dbName + "_b",
                        dbName + "_moved_dropped",
                    ]) {
                        assert.commandWorked(mongos.getDB(name).dropDatabase());
                    }
                    assert.commandWorked(
                        mongos.adminCommand({
                            enableSharding: dbName,
                            primaryShard: shard0.shardName,
                        }),
                    );

                    // Shard the collection so shard1 holds [0, MaxKey). T0 is a point at which
                    // shard1 still holds the watched collection, so a lookback from below T0 covers
                    // a range in which shard1 held data.
                    const collName = "coll_removed_shard_below_resume";
                    const db = mongos.getDB(dbName);
                    const {backfillFrom} = shardCollectionAcrossShards(collName);
                    const t0 = currentClusterTime();

                    // Below T0, move the watched collection off shard1 and remove shard1. The
                    // whole-cluster event-time placement then no longer references shard1, so the
                    // lookback does not read shard1's window [T+1, T0). This is the removed-shard
                    // behavior: a removed shard's events are dropped by design, and the stream must
                    // still make progress on the remaining shard.
                    assert.commandWorked(
                        mongos.adminCommand({
                            moveChunk: `${dbName}.${collName}`,
                            find: {_id: 1},
                            to: shard0.shardName,
                            _waitForDelete: true,
                        }),
                    );
                    removeShardFromCluster(st, shard1.shardName);

                    const failPoints = [
                        configureFailPoint(mongos, "allowClientBackfillingStartAtOperationTime"),
                        configureFailPoint(shard0, "allowClientBackfillingStartAtOperationTime"),
                    ];
                    try {
                        withChangeStreamTest(mongos.getDB("admin"), (cst) => {
                            const cursor = cst.startWatchingAllChangesForCluster(
                                {cursor: {batchSize: 0}},
                                {
                                    startAtOperationTime: t0,
                                    backfillingStartAtOperationTime: backfillFrom,
                                    ignoreRemovedShards: true,
                                },
                            );

                            const sentinelId = "sentinel";
                            assert.commandWorked(
                                db.getCollection(collName).insertOne({_id: sentinelId}),
                            );
                            collectUntilSentinel(cst, cursor, collName, sentinelId);

                            // The removed shard must not be targeted by the lookback.
                            const refreshAttrs = placementRefreshAttrsBetween(
                                kClusterPlacementRefreshLogId,
                                backfillFrom,
                                t0,
                            );
                            for (const attr of refreshAttrs) {
                                assert(
                                    !attr.shards.includes(shard1.shardName),
                                    "a removed shard must not be targeted by the lookback",
                                    {attr, removedShard: shard1.shardName},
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
