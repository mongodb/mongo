/**
 * Confirms that a change stream rebuilt to scan the oplog from before its resume point (as the
 * router does for an end-of-transaction lookback) is not spuriously invalidated by an invalidating
 * command that happened before the resume point.
 *
 * The internal 'backfillingStartAtOperationTime' field is normally set only by the router's
 * transparent rebuild. The 'allowClientBackfillingStartAtOperationTime' fail point lets a test set
 * it directly, so the stream scans from an earlier point than its resume point. The drop of the
 * watched collection falls in that range: the stream must not treat it as a new invalidation,
 * because the stream has already moved past it.
 *
 * It also confirms that a drop attempted while a multi-shard transaction is in flight on the
 * watched collection is blocked by the transaction's locks, so the stream is not invalidated until
 * the transaction completes and the drop can proceed.
 *
 * @tags: [
 *   assumes_stable_shard_list,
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

import {assertDropCollection} from "jstests/libs/collection_drop_recreate.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {configureFailPoint, withFailPoint} from "jstests/libs/fail_point_util.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {
    collectUntil,
    collectUntilInvalidate,
    collectUntilSentinel,
    getBackfillFloorAfterPlacementHistoryInit,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    waitForClusterTime,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

// Skip before starting the cluster in configurations that cannot run this test: implicit v1 change
// streams (the 'showEndOfTransaction' option needs the v2 reader) and multiversion suites (the
// option does not exist on every binary). Whether the feature flag is enabled on all nodes can
// only be checked once the cluster is up; see the 'isEndOfTransactionUsable' check below.
if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("change stream backfill does not spuriously invalidate", function () {
    const dbName = jsTestName();
    const dbB = jsTestName() + "_b"; // pinned to shard1, used by the multi-shard transaction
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
        });
        st.stopBalancer();
        mongos = st.s;
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
        );
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbB, primaryShard: st.shard1.shardName}),
        );
        // The multi-shard transaction below writes into this collection, so it must already exist.
        assert.commandWorked(mongos.getDB(dbB).getCollection(collName).insertOne({_id: 0}));
    });

    after(function () {
        st.stop();
    });

    function shardWatchedCollection() {
        st.shardColl(mongos.getDB(dbName).getCollection(collName), {_id: 1}, {_id: 10}, {_id: 10});
    }

    // Starts a background thread running a coordinated (multi-shard) transaction that writes one
    // document into 'coll' on each shard. The write into the watched collection lands on shard0
    // (the lower chunk), so the transaction holds locks on it. Its commit is hung on shard0 by the
    // 'hangBeforeCommitingTxn' fail point, so it stays in flight until the fail point is turned off.
    function startStraddlingTransaction() {
        const txnThread = new Thread(
            function (host, dbA, dbB, coll, withSession) {
                withSession(
                    new Mongo(host),
                    (session) => {
                        session.startTransaction({
                            readConcern: {level: "snapshot"},
                            writeConcern: {w: "majority"},
                        });
                        for (const dbName of [dbA, dbB]) {
                            assert.commandWorked(
                                session.getDatabase(dbName).getCollection(coll).insertOne({_id: 1}),
                            );
                        }
                        assert.commandWorked(session.commitTransaction_forTesting());
                    },
                    {causalConsistency: false},
                );
            },
            mongos.host,
            dbName,
            dbB,
            collName,
            withSession,
        );
        txnThread.start();
        return txnThread;
    }

    // Starts a background thread that drops the watched collection. The drop blocks on shard0 while
    // the transaction holds locks on the collection there.
    function startDropThread() {
        const dropThread = new Thread(
            function (host, dbName, collName) {
                return new Mongo(host).getDB(dbName).getCollection(collName).drop();
            },
            mongos.host,
            dbName,
            collName,
        );
        dropThread.start();
        return dropThread;
    }

    // Synthetic: the floor is injected by the test-only
    // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT
    // commitTimestamp. A transaction participating in this collection would block the drop below
    // the resume point.
    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "does not invalidate on a drop before the resume point",
        function () {
            shardWatchedCollection();
            const backfillFrom = getBackfillFloorAfterPlacementHistoryInit(
                st,
                mongos.getDB(dbName),
                mongos.getDB(dbName).getCollection(collName).getFullName(),
            );

            // Drop and recreate the watched collection, so a drop event precedes the stream's
            // start point while the collection still exists when the stream is opened.
            assertDropCollection(mongos.getDB(dbName), collName);
            shardWatchedCollection();

            const t0 = waitForClusterTime(mongos.getDB(dbName), st);

            // The internal backfilling start point is accepted by the router and by the shards
            // that parse the forwarded $changeStream spec.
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
                        // A collection drop only invalidates a single-collection stream, so keep this
                        // stream collection-scoped even under a whole-db/cluster passthrough.
                        doNotModifyInPassthroughs: true,
                    });

                    // Bound the stream after the backfill scan.
                    assert.commandWorked(
                        mongos.getDB(dbName).getCollection(collName).insertOne({_id: sentinelId}),
                    );

                    // Consume until the sentinel. A spurious invalidation closes the stream, so the
                    // helper fails instead of observing the sentinel.
                    collectUntilSentinel(cst, cursor, collName, sentinelId);
                });
            } finally {
                failPoints.forEach((fp) => fp.off());
            }
        },
    );

    // Synthetic: the floor is injected by the test-only
    // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT commitTimestamp.
    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "invalidates on a drop at the resume point when resuming from the drop's token",
        function () {
            const db = mongos.getDB(dbName);
            const coll = db.getCollection(collName);

            assertDropCollection(db, collName);
            shardWatchedCollection();
            const backfillFrom = getBackfillFloorAfterPlacementHistoryInit(
                st,
                db,
                coll.getFullName(),
            );

            const failPoints = [
                configureFailPoint(mongos, "allowClientBackfillingStartAtOperationTime"),
                configureFailPoint(st.shard0, "allowClientBackfillingStartAtOperationTime"),
                configureFailPoint(st.shard1, "allowClientBackfillingStartAtOperationTime"),
            ];
            try {
                // Capture the resume token of the drop event itself. A collection drop is not an
                // invalidation for a database-level stream, so that stream survives it and the drop
                // event (and its token) can be read.
                let dropToken = null;
                withChangeStreamTest(db, (cst) => {
                    const cursor = cst.startWatchingChanges({
                        pipeline: [{$changeStream: {showExpandedEvents: true}}],
                        collection: 1,
                    });

                    assert.commandWorked(coll.insertOne({_id: "pre"}));
                    assertDropCollection(db, collName);

                    const events = collectUntil(
                        cst,
                        cursor,
                        (event) => event.operationType === "drop",
                        {msg: "did not observe the drop event"},
                    );
                    const drop = events[events.length - 1];
                    assert(drop._id, "the drop event must carry a resume token", {drop});
                    dropToken = drop._id;
                });

                // Recreate the watched collection so the resumed stream has something to watch.
                shardWatchedCollection();

                // A collection-level stream that resumes 'startAfter' the drop's token and scans the
                // oplog from before the drop. The client resumed from the drop event itself, not
                // from an invalidate notification, so the drop must still close the stream, exactly
                // as it would for a stream that was not rebuilt.
                withChangeStreamTest(db, (cst) => {
                    const cursor = cst.startWatchingChanges({
                        pipeline: [
                            {
                                $changeStream: {
                                    showExpandedEvents: true,
                                    startAfter: dropToken,
                                    backfillingStartAtOperationTime: backfillFrom,
                                },
                            },
                        ],
                        collection: collName,
                        doNotModifyInPassthroughs: true,
                    });

                    collectUntilInvalidate(cst, cursor);
                });
            } finally {
                failPoints.forEach((fp) => fp.off());
            }
        },
    );

    // Synthetic: the floor is injected by the test-only
    // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT
    // commitTimestamp. The drop/recreate sequence below T0 would conflict with the lock held by a
    // transaction that could drive a real lookback for this collection.
    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "does not re-invalidate when resuming 'startAfter' an invalidate with a backfill",
        function () {
            const db = mongos.getDB(dbName);
            const coll = db.getCollection(collName);

            // Start from a clean state so the collection is freshly created below, producing a
            // pre-resume 'create' command event for the resumed stream to scan.
            assertDropCollection(db, collName);

            // Capture a backfill point before any event the resumed stream must scan, while the
            // oplog still holds it. It precedes the pre-resume history produced below.
            const backfillFrom = getBackfillFloorAfterPlacementHistoryInit(
                st,
                db,
                coll.getFullName(),
            );

            // Produce an invalidate event (the drop) preceded by a 'create' command event, so the
            // resumed stream below has pre-resume history to scan before it reaches the resume-point
            // invalidate.
            let invalidateToken;
            withChangeStreamTest(db, (cst) => {
                const cursor = cst.startWatchingChanges({
                    pipeline: [{$changeStream: {showExpandedEvents: true}}],
                    collection: collName,
                    // A collection drop only invalidates a single-collection stream, so keep this
                    // stream collection-scoped even under a whole-db/cluster passthrough.
                    doNotModifyInPassthroughs: true,
                });

                shardWatchedCollection();
                assert.commandWorked(coll.insertOne({_id: "pre"}));
                assertDropCollection(db, collName);

                collectUntilInvalidate(cst, cursor);
                invalidateToken = cst.getResumeToken(cursor);
                assert(invalidateToken, "expected to observe the invalidate event");
            });

            // Recreate the collection and insert a post-resume sentinel.
            shardWatchedCollection();
            assert.commandWorked(coll.insertOne({_id: sentinelId}));

            // Resume with 'startAfter' set to the invalidate token and an internal backfill point
            // that precedes the pre-resume history. The pre-resume events must not consume the
            // 'startAfter' state: otherwise the resume-point invalidate is mistaken for a new
            // invalidation and the stream closes.
            const failPoints = [
                configureFailPoint(mongos, "allowClientBackfillingStartAtOperationTime"),
                configureFailPoint(st.shard0, "allowClientBackfillingStartAtOperationTime"),
                configureFailPoint(st.shard1, "allowClientBackfillingStartAtOperationTime"),
            ];
            try {
                withChangeStreamTest(db, (cst) => {
                    const cursor = cst.startWatchingChanges({
                        pipeline: [
                            {
                                $changeStream: {
                                    showExpandedEvents: true,
                                    startAfter: invalidateToken,
                                    backfillingStartAtOperationTime: backfillFrom,
                                },
                            },
                        ],
                        collection: collName,
                        // The 'startAfter' token is a single-collection invalidate token, which only
                        // exists at collection scope; keep the stream collection-scoped.
                        doNotModifyInPassthroughs: true,
                    });

                    // Consume until the sentinel. A spurious invalidation closes the stream, so the
                    // helper fails instead of observing the sentinel.
                    collectUntilSentinel(cst, cursor, collName, sentinelId);
                });
            } finally {
                failPoints.forEach((fp) => fp.off());
            }
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "does not invalidate while an in-flight transaction holds the watched collection",
        function () {
            const db = mongos.getDB(dbName);
            shardWatchedCollection();

            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const hangFp = configureFailPoint(st.shard0, "hangBeforeCommitingTxn");
                    let txnThread = null;
                    let dropThread = null;
                    let events = [];
                    try {
                        txnThread = startStraddlingTransaction();
                        hangFp.wait();

                        withChangeStreamTest(db, (cst) => {
                            const cursor = cst.startWatchingChanges({
                                pipeline: [{$changeStream: {showEndOfTransaction: "required"}}],
                                collection: collName,
                                // A collection drop only invalidates a single-collection stream, so
                                // keep this stream collection-scoped even under a whole-db/cluster
                                // passthrough.
                                doNotModifyInPassthroughs: true,
                            });

                            // The in-flight transaction holds locks on the watched collection, so
                            // the drop cannot proceed and the stream cannot be invalidated while it
                            // is running.
                            dropThread = startDropThread();
                            sleep(3000);
                            assert(
                                db.getCollection(collName).exists(),
                                "the drop must be blocked while the transaction holds the " +
                                    "collection lock",
                            );

                            // Releasing the transaction lets the drop proceed, which invalidates
                            // the stream.
                            hangFp.off();
                            events = collectUntilInvalidate(cst, cursor);
                        });
                    } finally {
                        hangFp.off();
                        if (txnThread) {
                            txnThread.join();
                        }
                        if (dropThread) {
                            dropThread.join();
                        }
                    }

                    // The transaction's events must be delivered before the drop invalidates the
                    // stream, i.e. the endOfTransaction event precedes the invalidate.
                    const invalidateIndex = events.findIndex(
                        (event) => event.operationType === "invalidate",
                    );
                    assert.gte(invalidateIndex, 0, "expected an invalidate event", {events});
                    const endOfTransactionIndex = events.findIndex(
                        (event) => event.operationType === "endOfTransaction",
                    );
                    assert.gte(endOfTransactionIndex, 0, "expected an endOfTransaction event", {
                        events,
                    });
                    assert.lt(
                        endOfTransactionIndex,
                        invalidateIndex,
                        "the endOfTransaction event must precede the invalidate",
                        {events},
                    );

                    // The transaction's own events carry an lsid; capture them and their tokens.
                    const txnEvents = events.filter((event) => event.lsid);
                    assert.gte(txnEvents.length, 1, "expected transaction events", {events});

                    for (const txnEvent of txnEvents) {
                        assert(txnEvent._id, "the transaction event must carry a resume token", {
                            txnEvent,
                        });
                    }

                    // Resuming from a transaction event's token forces the router to rebuild the
                    // stream to look back for the transaction's commit floor: the event's timestamp
                    // is past the transaction's prepare floor, so a real end-of-transaction backfill
                    // rebuild is triggered reliably. Prove it by forcing the rebuild to fail.
                    withChangeStreamTest(db, (cst) => {
                        const resumed = cst.startWatchingChanges({
                            pipeline: [
                                {
                                    $changeStream: {
                                        showEndOfTransaction: "required",
                                        resumeAfter: txnEvents[0]._id,
                                    },
                                },
                            ],
                            collection: collName,
                            doNotModifyInPassthroughs: true,
                        });
                        withFailPoint(
                            mongos,
                            "failEndOfTransactionBackfillRebuild",
                            () => {
                                let code = null;
                                try {
                                    collectUntilInvalidate(cst, resumed);
                                } catch (e) {
                                    code = e.code;
                                }
                                assert.eq(
                                    code,
                                    280,
                                    "resuming from a transaction event must trigger an " +
                                        "end-of-transaction backfill rebuild",
                                );
                            },
                            {data: {errorCode: 280}},
                        );
                    });

                    // The collection has been dropped, but the transaction's events are still in
                    // the oplog. Resuming from each transaction event's token must rebuild the
                    // stream and re-deliver the original events that followed it, up to and
                    // including the invalidate.
                    for (const txnEvent of txnEvents) {
                        const expected = events
                            .slice(events.indexOf(txnEvent) + 1)
                            .map((event) => event.operationType);
                        withChangeStreamTest(db, (cst) => {
                            const resumed = cst.startWatchingChanges({
                                pipeline: [
                                    {
                                        $changeStream: {
                                            showEndOfTransaction: "required",
                                            resumeAfter: txnEvent._id,
                                        },
                                    },
                                ],
                                collection: collName,
                                doNotModifyInPassthroughs: true,
                            });
                            const redelivered = collectUntilInvalidate(cst, resumed).map(
                                (event) => event.operationType,
                            );
                            assert.eq(
                                redelivered,
                                expected,
                                "the resumed stream did not re-deliver the original events",
                                {txnEvent, redelivered, expected},
                            );
                        });
                    }
                },
            );
        },
    );
});
