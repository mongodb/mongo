/**
 * Verifies that restrictive end-of-transaction parameters can be relaxed for a single change
 * stream with inline query settings.
 *
 * The server parameters 'internalChangeStreamEndOfTransactionMaxRebuilds' and
 * 'internalChangeStreamEndOfTransactionMaxLookbackSeconds' bound how far a stream may backfill, and
 * 'internalChangeStreamEndOfTransactionEvictionDelaySeconds' bounds how long a tracked transaction
 * may remain incomplete before the router evicts it. Existing tests check that a stream fails, or
 * drops an event, when it exceeds those bounds. Here the parameters are set to restrictive values,
 * while the change streams override the corresponding query knobs. The backfills must still run,
 * the overdue entry must stay buffered, and the endOfTransaction events must be delivered.
 *
 * @tags: [
 *   assumes_stable_shard_list,
 *   featureFlagAllowUserFacingQuerySettings,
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

import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {after, before, beforeEach, describe} from "jstests/libs/mochalite.js";
import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {ServerStatusMetrics} from "jstests/libs/query/change_stream_metrics_util.js";
import {
    latestCapCommitEntry,
    releaseHungCommit,
    startHungShardedTransaction,
    waitForHungCommit,
    withTwoStraddlingTransactions,
} from "jstests/libs/query/change_stream_end_of_transaction_util.js";
import {
    advanceClusterTime,
    assertGetMoreFailsWithExpectedError,
    collectUntil,
    collectUntilSentinel,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("endOfTransaction backfill knobs overridden by query settings", function () {
    const dbA = jsTestName() + "_a"; // pinned to shard0
    const dbB = jsTestName() + "_b"; // pinned to shard1
    const collCapControl = "coll_cap_control";
    const collCapOverride = "coll_cap_override";
    const collLookbackControl = "coll_lookback_control";
    const collLookbackOverride = "coll_lookback_override";
    const collEvictionWhenAvailable = "coll_eviction_when_available";
    const collEvictionRequired = "coll_eviction_required";
    const collEvictionBarrierA = "coll_eviction_barrier_a";
    const collEvictionBarrierB = "coll_eviction_barrier_b";
    const lookbackParam = "internalChangeStreamEndOfTransactionMaxLookbackSeconds";
    const evictionParam = "internalChangeStreamEndOfTransactionEvictionDelaySeconds";
    const rebuildKnob = "changeStreamEndOfTransactionMaxRebuilds";
    const lookbackKnob = "changeStreamEndOfTransactionMaxLookbackSeconds";
    const evictionKnob = "changeStreamEndOfTransactionEvictionDelaySeconds";
    const restrictiveRebuilds = 1;
    const restrictiveLookbackSeconds = 1;
    const restrictiveEvictionSeconds = 1;
    const extendedEvictionSeconds = 600;

    let st;
    let mongos;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            rs: {nodes: 1, setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1}},
            configOptions: {
                setParameter: {periodicNoopIntervalSecs: 1, writePeriodicNoops: true},
            },
        });
        st.stopBalancer();
        mongos = st.s;

        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbA, primaryShard: st.shard0.shardName}),
        );
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbB, primaryShard: st.shard1.shardName}),
        );
    });

    beforeEach(function () {
        for (const dbName of [dbA, dbB]) {
            for (const coll of [
                collCapControl,
                collCapOverride,
                collLookbackControl,
                collLookbackOverride,
                collEvictionWhenAvailable,
                collEvictionRequired,
                collEvictionBarrierA,
                collEvictionBarrierB,
            ]) {
                const collection = assertDropAndRecreateCollection(st.s.getDB(dbName), coll);
                assert.commandWorked(collection.insertOne({_id: 0}));
            }
        }
    });

    after(function () {
        if (st) {
            st.stop();
        }
    });

    // Drives the fixture cursor until 'expectedCount' endOfTransaction events have been delivered.
    // A fatal failure, including one from exceeding a rebuild cap, propagates out of getNextChanges.
    function collectEndOfTransactionEvents(cst, cursor, expectedCount) {
        const events = [];
        collectUntil(
            cst,
            cursor,
            (event) => {
                if (event.operationType === "endOfTransaction") {
                    events.push(event);
                }
                return events.length >= expectedCount;
            },
            {msg: "did not observe the expected endOfTransaction events"},
        );
        return events;
    }

    /**
     * Runs a transaction that commits on shard0 while its commit is held on shard1, then opens a
     * cluster-wide stream at shard1's commit time. The transaction's floor lies more than
     * 'restrictiveLookbackSeconds' behind that start point, so its accounting record requires a
     * lookback beyond the restrictive limit. The sentinel bounds the read.
     */
    function runLookbackScenario(coll, querySettings) {
        const collKey = dbA + "." + coll;
        const sentinelId = "lookbackSentinel";
        let txnThread = null;
        let joined = false;
        try {
            return runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {
                    allowEndOfTransaction: true,
                    [lookbackParam]: restrictiveLookbackSeconds,
                },
                () => {
                    txnThread = startHungShardedTransaction({
                        mongos,
                        dbA,
                        dbB,
                        coll,
                        id: "lookback",
                        shardToHangHost: st.shard1.host,
                    });
                    waitForHungCommit(st.shard1);

                    const shard0Entry = latestCapCommitEntry(st.shard0, collKey);
                    assert(shard0Entry, "shard0 did not write a commit entry", {collKey});
                    const shard0CommitTs = shard0Entry.ts;

                    // Shard1's commit entry, and thus the stream's start point, must be far enough
                    // after shard0's commit entry to exceed the restrictive lookback distance.
                    assert.soon(() => {
                        advanceClusterTime(mongos.getDB("admin"));
                        const clusterTime = st.rs1.getPrimary().adminCommand({ping: 1})
                            .$clusterTime.clusterTime;
                        return (
                            clusterTime.getTime() - shard0CommitTs.getTime() >=
                            restrictiveLookbackSeconds + 2
                        );
                    }, "cluster time did not advance past the restrictive lookback window");

                    releaseHungCommit(st.shard1);
                    txnThread.join();
                    joined = true;

                    const shard1Entry = latestCapCommitEntry(st.shard1, collKey);
                    assert(shard1Entry, "shard1 did not write a commit entry", {collKey});
                    const shard1CommitTs = shard1Entry.ts;
                    assert.gt(
                        timestampCmp(shard1CommitTs, shard0CommitTs),
                        0,
                        "expected the participants to commit at different cluster times",
                        {shard0CommitTs, shard1CommitTs},
                    );

                    return withChangeStreamTest(mongos.getDB("admin"), (cst) => {
                        const cursor = cst.startWatchingAllChangesForCluster(
                            {cursor: {batchSize: 1}},
                            {
                                showEndOfTransaction: "required",
                                showExpandedEvents: true,
                                startAtOperationTime: shard1CommitTs,
                            },
                            querySettings,
                        );
                        assert.commandWorked(
                            mongos.getDB(dbA).getCollection(coll).insertOne({_id: sentinelId}),
                        );
                        return collectUntilSentinel(cst, cursor, coll, sentinelId);
                    });
                },
            );
        } finally {
            try {
                releaseHungCommit(st.shard1);
            } catch (e) {
                jsTest.log.info("clearing the commit failpoint failed", {e});
            }
            if (txnThread && !joined) {
                txnThread.join();
            }
        }
    }

    // The router's count of overdue entries evicted by the end-of-transaction synthesis stage.
    function getEvictedCount() {
        const cs = ServerStatusMetrics.getCsMetrics(mongos.getDB("admin"));
        return (
            (((cs.endOfTransaction || {}).synthesis || {}).transactions || {}).evictedEntries || 0
        );
    }

    function getTrackedBytes() {
        return ServerStatusMetrics.getEndOfTransactionTrackedBytes(mongos.getDB("admin")) || 0;
    }

    function latestOplogTs(node) {
        return node.getDB("local").oplog.rs.find().sort({$natural: -1}).limit(1).next().ts;
    }

    /**
     * Holds a cross-shard transaction's commit on shard1, advances oplog time past the restrictive
     * eviction lifetime, drains post-deadline barriers so a sweep runs on the still-incomplete
     * entry, then releases the commit. The stream is opened before the transaction and carries
     * 'querySettings' so its eviction knob takes effect on every getMore.
     */
    function runEvictionScenario(coll, showEndOfTransaction, querySettings) {
        const collKey = dbA + "." + coll;
        const sentinelId = "evictionSentinel";
        let txnThread = null;
        let joined = false;
        try {
            return runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {
                    allowEndOfTransaction: true,
                    [evictionParam]: restrictiveEvictionSeconds,
                },
                () =>
                    withChangeStreamTest(mongos.getDB("admin"), (cst) => {
                        const cursor = cst.startWatchingAllChangesForCluster(
                            {cursor: {batchSize: 1}},
                            {showEndOfTransaction},
                            querySettings,
                        );
                        const evictedBefore = getEvictedCount();
                        const trackedBytesBefore = getTrackedBytes();
                        const seen = [];
                        const poll = () => {
                            const event = cst.getNextChange(cursor, {blocking: false});
                            if (event !== null) {
                                seen.push(event);
                            }
                        };

                        // The tracked-bytes gauge falls back to its baseline once the commit is
                        // released, so the metrics diff has to end while the transaction is still
                        // incomplete.
                        const delta = ServerStatusMetrics.withServerStatusMetrics(
                            mongos.getDB("admin"),
                            () => {
                                txnThread = startHungShardedTransaction({
                                    mongos,
                                    dbA,
                                    dbB,
                                    coll,
                                    id: "eviction",
                                    shardToHangHost: st.shard1.host,
                                });
                                waitForHungCommit(st.shard1);

                                const shard0Entry = latestCapCommitEntry(st.shard0, collKey);
                                assert(shard0Entry, "shard0 did not write a commit entry", {
                                    collKey,
                                });
                                const commitTs = shard0Entry.ts;

                                // The router must have buffered the incomplete transaction before
                                // we judge whether it was evicted.
                                assert.soon(() => {
                                    poll();
                                    return getTrackedBytes() > trackedBytesBefore;
                                }, "timed out waiting for the router to buffer the held transaction");

                                // Move both shards' oplogs beyond the server parameter's lifetime.
                                // At this point the entry is overdue unless the stream's knob
                                // override extends it.
                                assert.soon(() => {
                                    poll();
                                    return (
                                        latestOplogTs(st.shard0).getTime() >=
                                            commitTs.getTime() + restrictiveEvictionSeconds + 1 &&
                                        latestOplogTs(st.shard1).getTime() >=
                                            commitTs.getTime() + restrictiveEvictionSeconds + 1
                                    );
                                }, "oplog time did not advance past the restrictive eviction lifetime");

                                // The merger's position only advances when it sees post-deadline
                                // events. Drain barriers on both shards before releasing the commit,
                                // so a sweep runs on an overdue entry while the transaction is still
                                // incomplete.
                                const barrierId = "evictionBarrier";
                                const isBarrierEvent = (event, coll) =>
                                    event.operationType === "insert" &&
                                    event.ns &&
                                    event.ns.coll === coll &&
                                    event.documentKey &&
                                    event.documentKey._id === barrierId;
                                assert.commandWorked(
                                    mongos
                                        .getDB(dbA)
                                        .getCollection(collEvictionBarrierA)
                                        .insertOne({_id: barrierId}),
                                );
                                assert.commandWorked(
                                    mongos
                                        .getDB(dbB)
                                        .getCollection(collEvictionBarrierB)
                                        .insertOne({_id: barrierId}),
                                );
                                let seenBarrierA = false;
                                let seenBarrierB = false;
                                seen.push(
                                    ...collectUntil(
                                        cst,
                                        cursor,
                                        (event) => {
                                            if (isBarrierEvent(event, collEvictionBarrierA)) {
                                                seenBarrierA = true;
                                            }
                                            if (isBarrierEvent(event, collEvictionBarrierB)) {
                                                seenBarrierB = true;
                                            }
                                            return seenBarrierA && seenBarrierB;
                                        },
                                        {msg: "timed out waiting for post-deadline barrier events"},
                                    ),
                                );
                                poll();
                            },
                        );
                        const eot = ServerStatusMetrics.extractEndOfTransactionDelta(delta);
                        assert.eq(
                            0,
                            eot.evictedEntries,
                            "the overdue entry must not be evicted while its lifetime is extended",
                            {eot},
                        );
                        assert.gt(eot.trackedBytes, 0, "the overdue entry must still be buffered", {
                            eot,
                        });
                        assert(
                            !seen.some((event) => event.operationType === "endOfTransaction"),
                            "the transaction must stay incomplete while oplog time advances",
                            {seen},
                        );

                        releaseHungCommit(st.shard1);
                        txnThread.join();
                        joined = true;

                        assert.commandWorked(
                            mongos.getDB(dbA).getCollection(coll).insertOne({_id: sentinelId}),
                        );
                        seen.push(...collectUntilSentinel(cst, cursor, coll, sentinelId));
                        return {
                            events: seen,
                            evictedBefore,
                            evictedAfter: getEvictedCount(),
                        };
                    }),
            );
        } finally {
            releaseHungCommit(st.shard1);
            if (txnThread && !joined) {
                txnThread.join();
            }
        }
    }

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "fails at the server-parameter rebuild cap without an override",
        function () {
            withTwoStraddlingTransactions(
                restrictiveRebuilds,
                collCapControl,
                (cst, cursor, getMoreColl, release) => {
                    release();
                    assertGetMoreFailsWithExpectedError({
                        db: mongos.getDB("admin"),
                        cursorId: cursor.id,
                        collName: getMoreColl,
                        expectedError: (res) =>
                            res.code === ErrorCodes.ChangeStreamFatalError &&
                            res.errmsg.includes(rebuildKnob),
                        msg: "the stream did not fail after exceeding the rebuild cap",
                    });
                },
                {mongos, st, dbA, dbB},
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "rebuilds past the server-parameter cap when the cap is overridden by query settings",
        function () {
            const delta = ServerStatusMetrics.withServerStatusMetrics(mongos.getDB("admin"), () => {
                withTwoStraddlingTransactions(
                    restrictiveRebuilds,
                    collCapOverride,
                    (cst, cursor, getMoreColl, release) => {
                        release();
                        const events = collectEndOfTransactionEvents(cst, cursor, 2);
                        assert.eq(
                            2,
                            events.length,
                            "both backfilled transactions must be completed",
                            {events},
                        );
                    },
                    {
                        mongos,
                        st,
                        dbA,
                        dbB,
                        querySettings: {queryKnobs: {[rebuildKnob]: 2}},
                    },
                );
            });

            const eot = ServerStatusMetrics.extractEndOfTransactionDelta(delta);
            assert.gte(eot.emitted, 2, "both endOfTransaction events must be emitted", {eot});
            assert.eq(0, eot.rebuildsFailed, "no rebuild must have failed", {eot});
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "refuses a lookback beyond the server-parameter limit without an override",
        function () {
            const err = assert.throws(
                () => runLookbackScenario(collLookbackControl, undefined),
                [],
                "the lookback beyond the server-parameter limit must fail the required stream",
            );
            assert.eq(ErrorCodes.ChangeStreamFatalError, err.code, {err});
            assert(err.message.includes(lookbackKnob), "the failure must name the lookback knob", {
                err,
            });
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "uses a lookback beyond the server-parameter limit when it is overridden by query settings",
        function () {
            const delta = ServerStatusMetrics.withServerStatusMetrics(mongos.getDB("admin"), () => {
                const events = runLookbackScenario(collLookbackOverride, {
                    queryKnobs: {[lookbackKnob]: 3600},
                });
                const eots = events.filter((event) => event.operationType === "endOfTransaction");
                assert.eq(1, eots.length, "the backfilled transaction must be completed", {events});
            });

            const eot = ServerStatusMetrics.extractEndOfTransactionDelta(delta);
            assert.eq(0, eot.lookbackDistanceExceeded, "the lookback must not be refused", {eot});
            assert.gte(eot.emitted, 1, "the backfilled event must be emitted", {eot});
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "does not evict an overdue entry when the eviction lifetime is extended for a whenAvailable stream",
        function () {
            const {events, evictedBefore, evictedAfter} = runEvictionScenario(
                collEvictionWhenAvailable,
                "whenAvailable",
                {queryKnobs: {[evictionKnob]: extendedEvictionSeconds}},
            );
            assert.eq(evictedBefore, evictedAfter, "the overdue entry must not be evicted", {
                evictedBefore,
                evictedAfter,
            });
            const eots = events.filter((event) => event.operationType === "endOfTransaction");
            assert.eq(1, eots.length, "the held transaction must emit its event", {events});
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbA),
        "does not fail a required stream when the eviction lifetime is extended past the server parameter",
        function () {
            const {events, evictedBefore, evictedAfter} = runEvictionScenario(
                collEvictionRequired,
                "required",
                {queryKnobs: {[evictionKnob]: extendedEvictionSeconds}},
            );
            assert.eq(evictedBefore, evictedAfter, "the overdue entry must not be evicted", {
                evictedBefore,
                evictedAfter,
            });
            const eots = events.filter((event) => event.operationType === "endOfTransaction");
            assert.eq(1, eots.length, "the held transaction must emit its event", {events});
        },
    );
});
