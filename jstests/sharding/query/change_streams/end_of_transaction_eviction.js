/**
 * Confirms that the router's end-of-transaction synthesis stage evicts a transaction whose
 * participant record never arrives within 'internalChangeStreamEndOfTransactionEvictionDelaySeconds'
 * of oplog time, end-to-end.
 *
 * A cross-shard transaction commits through two-phase commit with shard0 as coordinator. The
 * coordinator's commit to the remote participant (shard1) is held, so shard0's accounting record
 * reaches the router while shard1's does not. Periodic noops keep advancing shard1's high water
 * mark, so the router's merge position moves past the transaction and the entry becomes overdue:
 *  - a 'required' stream fails with ChangeStreamEndOfTransactionEvicted;
 *  - a 'whenAvailable' stream drops the entry, never emits the event, and counts the eviction.
 *
 * A stream opened while such a commit is held is rebuilt for an end-of-transaction lookback. The
 * rebuild resumes at the consumer's resume point but re-scans the records before it, so a record
 * older than the eviction delay is delivered while the merger's high water mark already sits at the
 * resume point. Eviction must not treat that record as overdue before the other participant's
 * record arrives.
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

import {withFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {
    assertGetMoreFailsWithExpectedError,
    collectUntilSentinel,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {ServerStatusMetrics} from "jstests/libs/query/change_stream_metrics_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

// Skip before starting the cluster in configurations that cannot run this test: implicit v1 change
// streams (the 'showEndOfTransaction' option needs the v2 reader) and multiversion suites (the
// option does not exist on every binary). Whether the feature flag is enabled on all nodes can
// only be checked once the cluster is up; see the 'itWhenEndOfTransactionIsUsable' checks below.
if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("end-of-transaction eviction on the router", function () {
    const dbName = jsTestName();
    const collName = "coll";
    const kDelayParam = "internalChangeStreamEndOfTransactionEvictionDelaySeconds";

    let st;
    // The delay in effect before the test overrides it, restored in after().
    let originalDelaySecs;
    let mongos;
    let nextTxnNumber = 1;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            rs: {
                nodes: 1,
                setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
            },
            other: {
                configOptions: {
                    setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
                },
            },
        });
        st.stopBalancer();
        mongos = st.s;

        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
        );
        // One chunk per shard: '_id: 100' lives on shard0 (the coordinator), '_id: 1' on shard1.
        assert.commandWorked(
            mongos.adminCommand({shardCollection: dbName + "." + collName, key: {_id: 1}}),
        );
        assert.commandWorked(
            mongos.adminCommand({split: dbName + "." + collName, middle: {_id: 100}}),
        );
        assert.commandWorked(
            mongos.adminCommand({
                moveChunk: dbName + "." + collName,
                find: {_id: 0},
                to: st.shard1.shardName,
            }),
        );

        originalDelaySecs = assert.commandWorked(
            mongos.adminCommand({getParameter: 1, [kDelayParam]: 1}),
        )[kDelayParam];
        // The smallest delay the knob accepts, so that the test does not wait for minutes.
        assert.commandWorked(mongos.adminCommand({setParameter: 1, [kDelayParam]: 1}));
    });

    after(function () {
        assert.commandWorked(
            mongos.adminCommand({setParameter: 1, [kDelayParam]: originalDelaySecs}),
        );
        st.stop();
    });

    // Every case needs the parameter enabled while its streams are open, independently of the
    // server parameter's default value.
    const itUsable = (name, block) =>
        itWhenEndOfTransactionIsUsable(
            () => mongos.getDB(dbName),
            name,
            function () {
                runWithParamsAllNonConfigNodes(
                    mongos.getDB("admin"),
                    {allowEndOfTransaction: true},
                    () => block.call(this),
                );
            },
        );

    // The router's count of entries evicted by the synthesis stage; 0 when not yet reported.
    function getEvictedCount() {
        const cs = ServerStatusMetrics.getCsMetrics(mongos.getDB("admin"));
        return (
            (((cs.endOfTransaction || {}).synthesis || {}).transactions || {}).evictedEntries || 0
        );
    }

    function getEvictedErrorCount() {
        const cs = ServerStatusMetrics.getCsMetrics(mongos.getDB("admin"));
        return ((cs.error || {}).nonRetriable || {}).endOfTransactionEvicted || 0;
    }

    function getFatalErrorCount() {
        const cs = ServerStatusMetrics.getCsMetrics(mongos.getDB("admin"));
        return ((cs.error || {}).nonRetriable || {}).changeStreamFatalError || 0;
    }

    // The router's current estimated bytes held by the synthesis stage's buffered transactions; 0
    // when nothing is buffered.
    function getTrackedBytes() {
        return ServerStatusMetrics.getEndOfTransactionTrackedBytes(mongos.getDB("admin")) || 0;
    }

    // Runs a cross-shard transaction whose commit to shard1 is held, calls 'whileHeld' once shard0
    // has committed, then lets the commit finish.
    function commitWithHeldParticipant(whileHeld) {
        const txnNumber = NumberLong(nextTxnNumber++);
        // Unique ids per transaction: '_id: 100 + n' lives on shard0, '_id: n' on shard1.
        const shard0Id = 100 + Number(txnNumber);
        const shard1Id = Number(txnNumber);
        let awaitCommit;
        withSession(mongos, (session) => {
            const lsid = session.getSessionId();
            const sessionDb = session.getDatabase(dbName);
            try {
                runWithParamsAllNonConfigNodes(
                    mongos.getDB("admin"),
                    {allowEndOfTransaction: true},
                    () => {
                        assert.commandWorked(
                            sessionDb.runCommand({
                                insert: collName,
                                documents: [{_id: shard0Id}],
                                lsid,
                                txnNumber,
                                startTransaction: true,
                                autocommit: false,
                                readConcern: {level: "snapshot"},
                            }),
                        );
                        assert.commandWorked(
                            sessionDb.runCommand({
                                insert: collName,
                                documents: [{_id: shard1Id}],
                                lsid,
                                txnNumber,
                                autocommit: false,
                            }),
                        );
                        withFailPoint(
                            st.shard0,
                            "hangWhileTargetingRemoteHost",
                            (fp) => {
                                awaitCommit = startParallelShell(
                                    `assert.commandWorked(db.getSiblingDB('admin').runCommand({` +
                                        `commitTransaction: 1, lsid: ${tojson(lsid)}, ` +
                                        `txnNumber: NumberLong(${txnNumber}), autocommit: false}));`,
                                    mongos.port,
                                );
                                fp.wait();
                                // shard0 has committed locally; shard1's commit is held.
                                assert.soon(
                                    () =>
                                        st.shard0
                                            .getDB("local")
                                            .oplog.rs.find({
                                                "lsid.id": lsid.id,
                                                txnNumber,
                                                "o.commitTransaction": 1,
                                            })
                                            .itcount() === 1,
                                    "timed out waiting for shard0's commitTransaction entry",
                                );
                                whileHeld();
                            },
                            {data: {twoPhaseCommitStage: "decision"}},
                        );
                        awaitCommit();
                        awaitCommit = undefined;
                    },
                );
            } finally {
                if (awaitCommit) {
                    awaitCommit();
                }
            }
        });
    }

    itUsable("a required stream fails when a participant's record never arrives", function () {
        withChangeStreamTest(mongos.getDB(dbName), (cst) => {
            const evictedBefore = getEvictedCount();
            const evictedErrorsBefore = getEvictedErrorCount();
            const fatalErrorsBefore = getFatalErrorCount();
            const cursor = cst.startWatchingChanges({
                pipeline: [{$changeStream: {showEndOfTransaction: "required"}}],
                collection: collName,
            });
            commitWithHeldParticipant(() => {
                const error = assertGetMoreFailsWithExpectedError({
                    db: mongos.getDB(dbName),
                    cursorId: cursor.id,
                    collName,
                    expectedError: (res) =>
                        res.code === ErrorCodes.ChangeStreamEndOfTransactionEvicted,
                    msg: "timed out waiting for the stream to fail on the evicted transaction",
                });
                assert(
                    error.errmsg.includes("within 1 seconds of oplog time") &&
                        error.errmsg.includes("missing shards: " + st.shard1.shardName),
                    "unexpected error message for the evicted transaction",
                    {error},
                );
                // The failure is also observable through the router's metric.
                assert.eq(
                    getEvictedCount(),
                    evictedBefore + 1,
                    "a required stream's eviction must be counted",
                );
                // The failure is counted under its own error counter, not the generic fatal one.
                assert.eq(
                    getEvictedErrorCount(),
                    evictedErrorsBefore + 1,
                    "the eviction error must be counted under nonRetriable.endOfTransactionEvicted",
                );
                assert.eq(
                    getFatalErrorCount(),
                    fatalErrorsBefore,
                    "the eviction error must not be counted as a generic ChangeStreamFatalError",
                );
                // The router logs the eviction, naming the shard whose record never arrived.
                checkLog.containsJson(mongos, 13963503, {
                    delaySeconds: 1,
                    missingShards: [st.shard1.shardName],
                    evictedCount: 1,
                });
            });
        });
    });

    itUsable("a whenAvailable stream drops the overdue entry and counts the eviction", function () {
        withChangeStreamTest(mongos.getDB(dbName), (cst) => {
            const cursor = cst.startWatchingChanges({
                pipeline: [{$changeStream: {showEndOfTransaction: "whenAvailable"}}],
                collection: collName,
            });
            const evictedBefore = getEvictedCount();
            const seen = [];
            const poll = () => {
                const res = assert.commandWorked(
                    mongos.getDB(dbName).runCommand({
                        getMore: cursor.id,
                        collection: collName,
                        maxTimeMS: 500,
                    }),
                );
                seen.push(...res.cursor.nextBatch);
            };

            commitWithHeldParticipant(() => {
                assert.soon(() => {
                    poll();
                    return getEvictedCount() > evictedBefore;
                }, "timed out waiting for the router to evict the overdue transaction");
            });

            // Bound the stream with a sentinel and drain everything up to it.
            assert.commandWorked(
                mongos.getDB(dbName).getCollection(collName).insertOne({_id: "sentinel"}),
            );
            seen.push(...collectUntilSentinel(cst, cursor, collName, "sentinel"));

            assert(
                !seen.some((e) => e.operationType === "endOfTransaction"),
                "an evicted transaction must not produce an endOfTransaction event",
                {seen},
            );
            assert.gte(getEvictedCount(), evictedBefore + 1);
            // The router logs that it dropped the entry, naming the shard whose record never
            // arrived.
            checkLog.containsJson(mongos, 13963504, {
                delaySeconds: 1,
                missingShards: [st.shard1.shardName],
                evictedCount: 1,
            });
        });
    });

    // The synthesis stage must report the estimated bytes of a buffered (incomplete) transaction
    // and release them once the transaction completes. The eviction delay is raised so the entry
    // cannot be evicted while the stream is observing it; the held commit is released at the end of
    // 'commitWithHeldParticipant', completing the transaction.
    itUsable(
        "reports the bytes of a buffered transaction and releases them on completion",
        function () {
            // Keep the entry buffered for the duration of the observation.
            assert.commandWorked(mongos.adminCommand({setParameter: 1, [kDelayParam]: 600}));
            try {
                withChangeStreamTest(mongos.getDB(dbName), (cst) => {
                    const cursor = cst.startWatchingChanges({
                        pipeline: [{$changeStream: {showEndOfTransaction: "whenAvailable"}}],
                        collection: collName,
                    });
                    const trackedBytesBefore = getTrackedBytes();

                    commitWithHeldParticipant(() => {
                        // Poll until the router has read shard0's accounting record. shard1's record
                        // is held, so the transaction stays incomplete and buffered.
                        assert.soon(() => {
                            assert.commandWorked(
                                mongos.getDB(dbName).runCommand({
                                    getMore: cursor.id,
                                    collection: collName,
                                    maxTimeMS: 500,
                                }),
                            );
                            return getTrackedBytes() > trackedBytesBefore;
                        }, "timed out waiting for the router to buffer the held transaction");
                    });

                    // Releasing the held commit completes the transaction: its event is emitted and
                    // its buffered bytes are released.
                    assert.commandWorked(
                        mongos
                            .getDB(dbName)
                            .getCollection(collName)
                            .insertOne({_id: "bytes-sentinel"}),
                    );
                    const seen = collectUntilSentinel(cst, cursor, collName, "bytes-sentinel");
                    assert(
                        seen.some((e) => e.operationType === "endOfTransaction"),
                        "the completed transaction must emit an endOfTransaction event",
                        {seen},
                    );
                    assert.eq(
                        getTrackedBytes(),
                        trackedBytesBefore,
                        "the transaction's buffered bytes must be released once it completes",
                    );
                });
            } finally {
                assert.commandWorked(mongos.adminCommand({setParameter: 1, [kDelayParam]: 1}));
            }
        },
    );

    // Two transactions buffered at the same time must be reported as more bytes than one. The
    // eviction delay is raised so neither entry is evicted while the stream observes them.
    itUsable("accumulates the bytes of several concurrently buffered transactions", function () {
        assert.commandWorked(mongos.adminCommand({setParameter: 1, [kDelayParam]: 600}));
        try {
            withChangeStreamTest(mongos.getDB(dbName), (cst) => {
                const cursor = cst.startWatchingChanges({
                    pipeline: [{$changeStream: {showEndOfTransaction: "whenAvailable"}}],
                    collection: collName,
                });
                const trackedBytesBefore = getTrackedBytes();

                // Polls the stream until the buffered bytes exceed 'threshold'.
                const pollUntilBytesAbove = (threshold) =>
                    assert.soon(() => {
                        assert.commandWorked(
                            mongos.getDB(dbName).runCommand({
                                getMore: cursor.id,
                                collection: collName,
                                maxTimeMS: 500,
                            }),
                        );
                        return getTrackedBytes() > threshold;
                    }, "timed out waiting for the router to buffer enough transactions");

                // Hold a first transaction's commit and let the router buffer it.
                commitWithHeldParticipant(() => {
                    pollUntilBytesAbove(trackedBytesBefore);
                    const oneBuffered = getTrackedBytes();

                    // Hold a second transaction's commit while the first is still buffered, so
                    // both entries are live and the reported bytes grow.
                    commitWithHeldParticipant(() => {
                        pollUntilBytesAbove(oneBuffered);
                    });
                });

                // Both transactions completed: their buffered bytes are fully released.
                assert.commandWorked(
                    mongos
                        .getDB(dbName)
                        .getCollection(collName)
                        .insertOne({_id: "multi-bytes-sentinel"}),
                );
                collectUntilSentinel(cst, cursor, collName, "multi-bytes-sentinel");
                assert.eq(
                    getTrackedBytes(),
                    trackedBytesBefore,
                    "all buffered transaction bytes must be released once every transaction " +
                        "completes",
                );
            });
        } finally {
            assert.commandWorked(mongos.adminCommand({setParameter: 1, [kDelayParam]: 1}));
        }
    });

    // Evicting an overdue entry must release the bytes it reported, exactly as completion does. The
    // entry is first buffered under a large eviction delay so the rise is observable without racing
    // eviction; the delay is then lowered so the next sweep evicts it. The drain is asserted while
    // the held participant's commit is still in flight: a late record after release would recreate
    // the entry.
    itUsable("evicting a buffered transaction releases its tracked bytes", function () {
        // Keep the entry buffered for the duration of the rise observation.
        assert.commandWorked(mongos.adminCommand({setParameter: 1, [kDelayParam]: 600}));
        try {
            withChangeStreamTest(mongos.getDB(dbName), (cst) => {
                const cursor = cst.startWatchingChanges({
                    pipeline: [{$changeStream: {showEndOfTransaction: "whenAvailable"}}],
                    collection: collName,
                });
                const trackedBytesBefore = getTrackedBytes();
                const evictedBefore = getEvictedCount();

                commitWithHeldParticipant(() => {
                    // Poll until the router has read shard0's accounting record. shard1's record
                    // is held, so the transaction stays buffered.
                    assert.soon(() => {
                        assert.commandWorked(
                            mongos.getDB(dbName).runCommand({
                                getMore: cursor.id,
                                collection: collName,
                                maxTimeMS: 500,
                            }),
                        );
                        return getTrackedBytes() > trackedBytesBefore;
                    }, "timed out waiting for the router to buffer the held transaction");
                    assert.eq(
                        getEvictedCount(),
                        evictedBefore,
                        "the buffered entry must not be evicted while the delay is raised",
                    );

                    // Lower the delay so the next sweep evicts the overdue entry. The eviction
                    // counter is bumped only after the entry's bytes are released, so once it
                    // moves the gauge must already be back at its baseline.
                    assert.commandWorked(mongos.adminCommand({setParameter: 1, [kDelayParam]: 1}));
                    assert.soon(() => {
                        assert.commandWorked(
                            mongos.getDB(dbName).runCommand({
                                getMore: cursor.id,
                                collection: collName,
                                maxTimeMS: 500,
                            }),
                        );
                        return getEvictedCount() > evictedBefore;
                    }, "timed out waiting for the router to evict the overdue transaction");
                    assert.eq(
                        getTrackedBytes(),
                        trackedBytesBefore,
                        "the evicted transaction's buffered bytes must be released",
                    );
                });

                // Releasing the held commit completes the transaction (whose entry was already
                // evicted); bound the stream with a sentinel and drain up to it.
                assert.commandWorked(
                    mongos
                        .getDB(dbName)
                        .getCollection(collName)
                        .insertOne({_id: "evict-bytes-sentinel"}),
                );
                collectUntilSentinel(cst, cursor, collName, "evict-bytes-sentinel");
            });
        } finally {
            assert.commandWorked(mongos.adminCommand({setParameter: 1, [kDelayParam]: 1}));
        }
    });

    itUsable(
        "a whenAvailable stream evicts several overdue transactions with different timestamps",
        function () {
            withChangeStreamTest(mongos.getDB(dbName), (cst) => {
                const cursor = cst.startWatchingChanges({
                    pipeline: [{$changeStream: {showEndOfTransaction: "whenAvailable"}}],
                    collection: collName,
                });
                const evictedBefore = getEvictedCount();
                const seen = [];
                const poll = () => {
                    const res = assert.commandWorked(
                        mongos.getDB(dbName).runCommand({
                            getMore: cursor.id,
                            collection: collName,
                            maxTimeMS: 500,
                        }),
                    );
                    seen.push(...res.cursor.nextBatch);
                };

                // Hold two transactions at once, with shard0's commit entries in different oplog
                // seconds, so that one sweep has to evict entries with distinct timestamps.
                commitWithHeldParticipant(() => {
                    const firstTs = latestOplogTs(st.shard0);
                    assert.soon(
                        () => latestOplogTs(st.shard0).getTime() >= firstTs.getTime() + 2,
                        "timed out waiting for the oplog to move on by two seconds",
                    );
                    commitWithHeldParticipant(() => {
                        assert.soon(() => {
                            poll();
                            return getEvictedCount() >= evictedBefore + 2;
                        }, "timed out waiting for both overdue transactions to be evicted");
                    });
                });

                assert.commandWorked(
                    mongos.getDB(dbName).getCollection(collName).insertOne({_id: "multi-sentinel"}),
                );
                seen.push(...collectUntilSentinel(cst, cursor, collName, "multi-sentinel"));
                assert(
                    !seen.some((e) => e.operationType === "endOfTransaction"),
                    "evicted transactions must not produce endOfTransaction events",
                    {seen},
                );
                // At least both entries were evicted. The metric counts entries, not transactions:
                // once the held commits are released, a late record for an already evicted
                // transaction creates a new entry, which can be evicted again.
                assert.gte(getEvictedCount(), evictedBefore + 2);
            });
        },
    );

    // The newest oplog entry's timestamp on 'node'.
    function latestOplogTs(node) {
        return node.getDB("local").oplog.rs.find().sort({$natural: -1}).limit(1).next().ts;
    }

    // Runs a cross-shard transaction to completion, so that both shards write their accounting
    // records promptly.
    function commitCrossShardTransaction() {
        const n = nextTxnNumber++;
        withSession(mongos, (session) => {
            session.startTransaction({
                readConcern: {level: "snapshot"},
                writeConcern: {w: "majority"},
            });
            const coll = session.getDatabase(dbName).getCollection(collName);
            assert.commandWorked(coll.insertOne({_id: 100 + n}));
            assert.commandWorked(coll.insertOne({_id: n}));
            assert.commandWorked(session.commitTransaction_forTesting());
        });
    }

    itUsable(
        "a lookback rebuild does not evict a bystander transaction older than the delay",
        function () {
            withChangeStreamTest(mongos.getDB(dbName), (cst) => {
                const evictedBefore = getEvictedCount();
                const heldTxnNumber = NumberLong(nextTxnNumber++);
                const heldShard0Id = 100 + Number(heldTxnNumber);
                const heldShard1Id = Number(heldTxnNumber);
                let awaitHeldCommit;
                let cursor;

                withSession(mongos, (session) => {
                    const lsid = session.getSessionId();
                    const sessionDb = session.getDatabase(dbName);
                    try {
                        runWithParamsAllNonConfigNodes(
                            mongos.getDB("admin"),
                            {allowEndOfTransaction: true},
                            () => {
                                // The held transaction X spans both shards. Its commit is held on
                                // both of them, after its commit timestamp (the lookback floor) has
                                // been chosen, so that neither shard has written its accounting
                                // record yet.
                                assert.commandWorked(
                                    sessionDb.runCommand({
                                        insert: collName,
                                        documents: [{_id: heldShard0Id}],
                                        lsid,
                                        txnNumber: heldTxnNumber,
                                        startTransaction: true,
                                        autocommit: false,
                                        readConcern: {level: "snapshot"},
                                    }),
                                );
                                assert.commandWorked(
                                    sessionDb.runCommand({
                                        insert: collName,
                                        documents: [{_id: heldShard1Id}],
                                        lsid,
                                        txnNumber: heldTxnNumber,
                                        autocommit: false,
                                    }),
                                );

                                const hold = {data: {uuid: lsid.id}};
                                withFailPoint(
                                    st.shard0,
                                    "hangBeforeCommitingTxn",
                                    (fp0) => {
                                        withFailPoint(
                                            st.shard1,
                                            "hangBeforeCommitingTxn",
                                            (fp1) => {
                                                awaitHeldCommit = startParallelShell(
                                                    `assert.commandWorked(db.getSiblingDB('admin')` +
                                                        `.runCommand({commitTransaction: 1, ` +
                                                        `lsid: ${tojson(lsid)}, ` +
                                                        `txnNumber: NumberLong(${heldTxnNumber}), ` +
                                                        `autocommit: false}));`,
                                                    mongos.port,
                                                );
                                                fp0.wait();
                                                fp1.wait();

                                                // A bystander transaction B commits on both
                                                // shards inside the range the rebuild will
                                                // re-scan, then oplog time moves on by more than
                                                // the 1 second delay.
                                                commitCrossShardTransaction();
                                                const bystanderTs = latestOplogTs(st.shard0);
                                                assert.soon(
                                                    () =>
                                                        latestOplogTs(st.shard0).getTime() >=
                                                        bystanderTs.getTime() + 3,
                                                    "timed out waiting for oplog time to pass the " +
                                                        "eviction delay",
                                                );

                                                // The stream starts after B but while X is
                                                // uncommitted, so X's commit floor precedes the
                                                // resume point.
                                                cursor = cst.startWatchingChanges({
                                                    pipeline: [
                                                        {
                                                            $changeStream: {
                                                                showEndOfTransaction: "required",
                                                            },
                                                        },
                                                    ],
                                                    collection: collName,
                                                });
                                            },
                                            hold,
                                        );
                                    },
                                    hold,
                                );
                                awaitHeldCommit();
                                awaitHeldCommit = undefined;
                            },
                        );
                    } finally {
                        if (awaitHeldCommit) {
                            awaitHeldCommit();
                        }
                    }
                });

                // X's records are live and its floor precedes the resume point, so the stream
                // rebuilds itself and re-scans from the floor. B's records are re-read from below
                // the resume point, older than the delay, while the merger's high water mark
                // already sits at the resume point. B completes there and is not re-delivered; the
                // stream must neither fail nor evict it.
                assert.commandWorked(
                    mongos
                        .getDB(dbName)
                        .getCollection(collName)
                        .insertOne({_id: "lookback-sentinel"}),
                );
                const events = collectUntilSentinel(cst, cursor, collName, "lookback-sentinel");

                // Only X's event is delivered: it needs the rebuild's re-scan to be synthesized,
                // and B was already behind the resume point.
                const eotEvents = events.filter((e) => e.operationType === "endOfTransaction");
                assert.eq(eotEvents.length, 1, "expected exactly the held transaction's event", {
                    events,
                });
                assert.eq(
                    getEvictedCount(),
                    evictedBefore,
                    "a record scanned by a lookback rebuild must not be evicted",
                );
            });
        },
    );
});
