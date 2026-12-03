/**
 * Tests the end-of-transaction lookback when the transaction's commit floor has fallen off the
 * oplog.
 *
 * A coordinated multi-shard transaction writes to two shards. Its commit entry is written at a
 * different cluster time on each shard: the coordinator (on the first write participant, shard0)
 * commits immediately, while shard1's commit is delayed with a failpoint. While shard1 is held,
 * filler is written to shard0 so that its oplog rolls past shard0's commit entry. shard1 is then
 * released, committing at a later cluster time that is still contained in its oplog.
 *
 * A change stream opened at shard1's commit time scans from a point at or after shard0's oldest
 * oplog entry, so the main scan succeeds. shard1's accounting record carries a commit floor below
 * the stream's start point, which requires a lookback to that floor. Because the floor has fallen
 * off shard0's oplog, the lookback cannot reconstruct the transaction:
 *
 *  - a stream opened with 'showEndOfTransaction: "required"' fails with 'ChangeStreamHistoryLost'.
 *  - a stream opened with 'showEndOfTransaction: "whenAvailable"' whose lookback is refused (the
 *    floor is further behind the resume point than the configured maximum lookback distance)
 *    continues and simply omits the transaction's 'endOfTransaction' event.
 *
 * @tags: [
 *   assumes_balancer_off,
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
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {skipTestIfSizeBasedOplogTruncationDisabled} from "jstests/libs/oplog_truncation_util.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {ServerStatusMetrics} from "jstests/libs/query/change_stream_metrics_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {extractUUIDFromObject} from "jstests/libs/uuid_util.js";

// Skip before starting the cluster in configurations that cannot run this test: implicit v1 change
// streams (the 'showEndOfTransaction' option needs the v2 reader) and multiversion suites (the
// option does not exist on every binary). Whether the feature flag is enabled on all nodes can
// only be checked once the cluster is up; see the 'isEndOfTransactionUsable' check below.
if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("endOfTransaction change stream lookback with a rolled-off commit floor", function () {
    const dbName = jsTestName();
    const collName = "coll";
    const ns = dbName + "." + collName;
    const sentinelId = "sentinel";
    // Distinct document ids per scenario, so the two scenarios can share the fixture.
    let scenarioCount = 0;

    let st;
    let mongos;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            rs: {
                nodes: 1,
                // A tiny oplog so it rolls with little filler, and a short checkpoint interval so
                // the oplog needed for crash recovery advances promptly and allows truncation.
                oplogSize: 1,
                // Disaggregated storage defaults to a 24-hour minimum retention window, which would
                // keep the oplog from rolling for the duration of the test even once it exceeds the
                // (tiny) size cap. A near-zero retention makes size-based truncation roll the oplog
                // promptly on both disaggregated and non-disaggregated storage.
                oplogMinRetentionHours: 0.000001,
                setParameter: {
                    writePeriodicNoops: true,
                    periodicNoopIntervalSecs: 1,
                    oplogTruncationCheckPeriodSeconds: 1,
                    syncdelay: 1,
                },
            },
            other: {
                enableBalancer: false,
                configOptions: {
                    setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
                },
            },
        });
        mongos = st.s;

        // The test relies on marker-based (size-based) oplog truncation to roll shard0's oplog past
        // its commit entry. That truncation can be disabled on disaggregated storage, in which case
        // the oplog would never roll and the test could not proceed.
        skipTestIfSizeBasedOplogTruncationDisabled(st.rs0.getPrimary(), () => st.stop());

        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
        );
        assert.commandWorked(mongos.adminCommand({shardCollection: ns, key: {shard: 1}}));
        assert.commandWorked(mongos.adminCommand({split: ns, middle: {shard: 0}}));
        assert.commandWorked(
            mongos.adminCommand({moveChunk: ns, find: {shard: -1}, to: st.shard0.shardName}),
        );
        assert.commandWorked(
            mongos.adminCommand({moveChunk: ns, find: {shard: 1}, to: st.shard1.shardName}),
        );
    });

    after(function () {
        st.stop();
    });

    // Reads from the primary's oplog, retrying if the oplog cap maintainer truncates the entry the
    // cursor is positioned on ('CappedPositionLost') while the oplog is rolling over.
    function oplogRead(replSet, read) {
        let value;
        assert.soon(
            () => {
                try {
                    value = read(replSet.getPrimary().getDB("local").oplog.rs);
                    return true;
                } catch (e) {
                    if (e.code !== ErrorCodes.CappedPositionLost) {
                        throw e;
                    }
                    return false;
                }
            },
            "timed out reading the oplog",
            60 * 1000,
            200,
            {runHangAnalyzer: false},
        );
        return value;
    }

    // Returns the timestamp of the oldest oplog entry on the given replica set.
    function oldestOplogEntry(replSet) {
        return oplogRead(replSet, (oplog) => oplog.find().sort({$natural: 1}).limit(1).next().ts);
    }

    // Returns the timestamp of the most recent oplog entry on the given replica set.
    function oplogTail(replSet) {
        return oplogRead(replSet, (oplog) => oplog.find().sort({$natural: -1}).limit(1).next().ts);
    }

    // Returns the 'commitTransaction' oplog entry written after 'afterTs', if any.
    function findCommitAfter(replSet, afterTs) {
        return oplogRead(replSet, (oplog) =>
            oplog.findOne({op: "c", "o.commitTransaction": 1, ts: {$gt: afterTs}}),
        );
    }

    /**
     * Runs the rolled-off-commit-floor scenario, opens a change stream at shard1's commit time with
     * the given 'showEndOfTransaction' mode, and returns the observed events and any error. The
     * caller is responsible for bounding the read with a sentinel when the stream is expected to
     * make progress.
     *
     * 'maxLookbackSeconds', when set, bounds the lookback distance so that a 'whenAvailable' stream
     * refuses the lookback instead of driving a rebuild that would fail.
     */
    function runScenario(mode, maxLookbackSeconds, consume) {
        const idBase = 100 * ++scenarioCount;
        const docOnShard0 = {_id: idBase, shard: -1};
        const docOnShard1 = {_id: idBase + 1, shard: 1};

        const shard0Primary = st.rs0.getPrimary();
        const shard1Primary = st.rs1.getPrimary();
        const shard0Tail = oplogTail(st.rs0);
        const shard1Tail = oplogTail(st.rs1);

        return withSession(
            mongos,
            (session) => {
                const sessionColl = session.getDatabase(dbName)[collName];
                session.startTransaction({writeConcern: {w: "majority"}});
                assert.commandWorked(sessionColl.insert(docOnShard0));
                assert.commandWorked(sessionColl.insert(docOnShard1));

                // Delay shard1's commit entry write.
                assert.commandWorked(
                    shard1Primary.adminCommand({
                        configureFailPoint: "hangBeforeCommitingTxn",
                        mode: "alwaysOn",
                        data: {uuid: session.getSessionId().id},
                    }),
                );

                const commitThread = new Thread(
                    function runCommit(mongosHost, lsidIdString, txnNumber) {
                        const conn = new Mongo(mongosHost);
                        return conn.adminCommand({
                            commitTransaction: 1,
                            lsid: {id: UUID(lsidIdString)},
                            txnNumber: NumberLong(txnNumber),
                            autocommit: false,
                            writeConcern: {w: "majority"},
                        });
                    },
                    mongos.host,
                    extractUUIDFromObject(session.getSessionId().id),
                    session.getTxnNumber_forTesting(),
                );

                let joined = false;
                try {
                    commitThread.start();

                    // shard0 is the coordinator and commits immediately; shard1 is held by the
                    // failpoint.
                    assert.soon(
                        () => findCommitAfter(st.rs0, shard0Tail),
                        "expected shard0 to write its commit entry",
                    );
                    const shard0CommitTs = findCommitAfter(st.rs0, shard0Tail).ts;

                    // Write filler to shard0 while shard1 is held, and let shard0's oplog roll past its
                    // own commit entry. shard0's participant has already committed, so its oplog is no
                    // longer pinned by this transaction.
                    const filler = shard0Primary.getDB(dbName).filler;
                    const largeStr = "a".repeat(1024 * 1024);
                    for (let i = 0; i < 8; i++) {
                        assert.commandWorked(filler.insert({s: largeStr}));
                    }
                    assert.soon(
                        () => timestampCmp(oldestOplogEntry(st.rs0), shard0CommitTs) > 0,
                        "expected shard0's oplog to roll past its commit entry",
                    );

                    // Freeze truncation so the oldest entry stays before shard1's (not-yet-written)
                    // commit time, keeping the main scan resumable. The fail point is checked at the top
                    // of every oplog cap maintainer loop iteration, so wait for the thread to actually
                    // reach it (and hang) before reading the oldest entry; otherwise a truncation racing
                    // with this read could advance the oldest entry past the stream's start point and
                    // fail the main scan instead of the lookback.
                    configureFailPoint(shard0Primary, "hangOplogCapMaintainerThread").wait();
                    const shard0OldestTs = oldestOplogEntry(st.rs0);

                    // Advance shard1's cluster time, then release its commit. The lookback floor is
                    // the transaction's commit timestamp (at or before shard0's commit entry), so
                    // wait until shard1's cluster time is far enough ahead of shard0's commit time
                    // that the lookback distance exceeds 'maxLookbackSeconds'. Otherwise a
                    // 'whenAvailable' stream would not refuse the lookback and would instead drive a
                    // rebuild that fails because the floor has rolled off the oplog.
                    assert.commandWorked(
                        mongos.getDB(dbName)[collName].insertOne({_id: idBase + 2, shard: 1}),
                    );
                    const requiredGapSecs = (maxLookbackSeconds ?? 0) + 2;
                    assert.soon(() => {
                        const clusterTime = shard1Primary.adminCommand({ping: 1}).$clusterTime
                            .clusterTime;
                        return clusterTime.getTime() - shard0CommitTs.getTime() >= requiredGapSecs;
                    }, "expected shard1's cluster time to advance well past shard0's commit time");
                    assert.commandWorked(
                        shard1Primary.adminCommand({
                            configureFailPoint: "hangBeforeCommitingTxn",
                            mode: "off",
                        }),
                    );
                    commitThread.join();
                    joined = true;

                    const shard1CommitTs = findCommitAfter(st.rs1, shard1Tail).ts;
                    assert.gt(
                        timestampCmp(shard1CommitTs, shard0CommitTs),
                        0,
                        "expected the participants to commit at different cluster times",
                        {shard0CommitTs, shard1CommitTs},
                    );
                    // The first participant's commit entry has fallen off shard0's oplog, while shard1's
                    // commit entry is still contained in shard1's oplog.
                    assert.gt(
                        timestampCmp(shard0OldestTs, shard0CommitTs),
                        0,
                        "expected the first commit entry to have fallen off shard0's oplog",
                        {shard0OldestTs, shard0CommitTs},
                    );
                    // The start point must still be resumable so the main scan succeeds and the lookback
                    // is what fails.
                    assert.lte(
                        timestampCmp(shard0OldestTs, shard1CommitTs),
                        0,
                        "expected shard0's oplog to still contain the stream's start point",
                        {shard0OldestTs, shard1CommitTs},
                    );

                    const run = () => {
                        // Open the stream through the ChangeStreamTest fixture: a change stream
                        // pipeline must not be opened directly, so that the fixture can manage
                        // retries and passthrough handling.
                        return withChangeStreamTest(mongos.getDB(dbName), (cst) => {
                            const cursor = cst.startWatchingChanges({
                                pipeline: [
                                    {
                                        $changeStream: {
                                            showEndOfTransaction: mode,
                                            showExpandedEvents: true,
                                            startAtOperationTime: shard1CommitTs,
                                        },
                                    },
                                ],
                                collection: collName,
                                aggregateOptions: {cursor: {batchSize: 0}},
                            });
                            return consume(cst, cursor);
                        });
                    };
                    return maxLookbackSeconds === undefined
                        ? run()
                        : runWithParamsAllNonConfigNodes(
                              mongos.getDB("admin"),
                              {
                                  internalChangeStreamEndOfTransactionMaxLookbackSeconds:
                                      maxLookbackSeconds,
                              },
                              run,
                          );
                } finally {
                    try {
                        shard1Primary.adminCommand({
                            configureFailPoint: "hangBeforeCommitingTxn",
                            mode: "off",
                        });
                    } catch (e) {
                        jsTest.log.info("clearing the commit failpoint failed", {e});
                    }
                    try {
                        shard0Primary.adminCommand({
                            configureFailPoint: "hangOplogCapMaintainerThread",
                            mode: "off",
                        });
                    } catch (e) {
                        jsTest.log.info("clearing the truncation failpoint failed", {e});
                    }
                    if (!joined) {
                        commitThread.join();
                    }
                }
            },
            {causalConsistency: false},
        );
    }

    // Issues a single getMore on the fixture cursor and returns the events it delivered. Uses the
    // fixture's 'getNextBatch' so that a transient resumable error is retried/restarted rather than
    // failing the test.
    function nextEvents(cst, cursor) {
        cst.getNextBatch(cursor);
        return cursor.nextBatch === undefined ? cursor.firstBatch : cursor.nextBatch;
    }

    // Consumes events until the stream raises an error, returning the error (and the events seen so
    // far). The read is bounded by 'assert.soon' so a stream that never fails is reported as a
    // failed assertion rather than hanging.
    function consumeUntilError(cst, cursor) {
        const events = [];
        let error = null;
        assert.soon(
            () => {
                try {
                    events.push(...nextEvents(cst, cursor));
                    return false;
                } catch (e) {
                    error = e;
                    return true;
                }
            },
            "expected the change stream to fail",
            30 * 1000,
        );
        return {events, error};
    }

    // Returns the timestamp that follows 'field' in a ChangeStreamHistoryLost message, e.g.
    // "scanStartTimestamp: Timestamp(123, 4)".
    function messageTimestamp(message, field) {
        const match = message.match(new RegExp(field + ": Timestamp\\((\\d+), (\\d+)\\)"));
        assert(match, `expected '${field}' in the failure message`, {message});
        return Timestamp(Number(match[1]), Number(match[2]));
    }

    // Bounds the stream with a sentinel insert, then consumes until it, asserting that no
    // endOfTransaction event is seen. 'assert.soon' (not 'assert.soonNoExcept') is used so that an
    // observed endOfTransaction event fails the assertion immediately instead of being retried.
    function consumeUntilSentinelWithoutEndOfTransaction(cst, cursor) {
        assert.commandWorked(mongos.getDB(dbName)[collName].insertOne({_id: sentinelId, shard: 1}));

        const events = [];
        assert.soon(
            () => {
                for (const event of nextEvents(cst, cursor)) {
                    events.push(event);
                    assert.neq(
                        event.operationType,
                        "endOfTransaction",
                        "a whenAvailable stream must not emit an endOfTransaction event when its lookback is refused",
                        {event},
                    );
                }
                return events.some(
                    (event) =>
                        event.operationType === "insert" &&
                        bsonWoCompare(event.documentKey._id, sentinelId) === 0,
                );
            },
            "did not observe the sentinel",
            30 * 1000,
            undefined,
            undefined,
            {events},
        );
        return events;
    }

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "fails in 'required' mode with ChangeStreamHistoryLost when the commit floor rolled off",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const {error} = runScenario("required", undefined, consumeUntilError);
                    assert(error, "expected the change stream to fail");
                    assert.eq(
                        ErrorCodes.ChangeStreamHistoryLost,
                        error.code,
                        "expected the change stream to fail with ChangeStreamHistoryLost",
                        {error},
                    );

                    // The failure must name the lookback floor as the scan start, not the
                    // user-visible resume point (which is still in the oplog), and say that the scan
                    // was a lookback. The floor is strictly below the resume point.
                    assert(
                        error.message.includes("lookback: true"),
                        "expected the failure to identify the scan as a lookback",
                        {error},
                    );
                    const scanStart = messageTimestamp(error.message, "scanStartTimestamp");
                    const resumeTs = messageTimestamp(error.message, "resumeTimestamp");
                    assert.lt(
                        timestampCmp(scanStart, resumeTs),
                        0,
                        "expected the lookback floor to be reported as the scan start, below the resume point",
                        {scanStart, resumeTs, error},
                    );
                },
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "continues in 'whenAvailable' mode without an endOfTransaction event when the lookback is refused",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const metricsDb = mongos.getDB(dbName);
                    const delta = ServerStatusMetrics.withServerStatusMetrics(metricsDb, () => {
                        // The lookback floor is refused because it lies further behind the resume
                        // point than the configured maximum distance, so the transaction is
                        // abandoned and the stream keeps going.
                        const {error} = runScenario(
                            "whenAvailable",
                            1,
                            consumeUntilSentinelWithoutEndOfTransaction,
                        );
                        assert(
                            !error,
                            "the whenAvailable stream must not fail when its lookback is refused",
                            {error},
                        );
                    });

                    // A refused lookback must be counted on the router.
                    assert.gte(
                        ServerStatusMetrics.extractEndOfTransactionDelta(delta)
                            .lookbackDistanceExceeded,
                        1,
                        "a refused end-of-transaction lookback must increment lookbackDistanceExceeded",
                        {delta},
                    );
                },
            );
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "fails in 'required' mode and counts the refusal when the lookback distance is exceeded",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const metricsDb = mongos.getDB(dbName);
                    let error = null;
                    const delta = ServerStatusMetrics.withServerStatusMetrics(metricsDb, () => {
                        // The lookback floor is further behind the resume point than the configured
                        // maximum distance, so a 'required' stream fails instead of abandoning the
                        // transaction.
                        ({error} = runScenario("required", 1, consumeUntilError));
                    });

                    assert(error, "expected the required stream to fail");
                    assert.eq(
                        ErrorCodes.ChangeStreamFatalError,
                        error.code,
                        "a required stream must fail with ChangeStreamFatalError when its lookback is refused",
                        {error},
                    );

                    // The refusal is counted on the router before the stream fails.
                    assert.gte(
                        ServerStatusMetrics.extractEndOfTransactionDelta(delta)
                            .lookbackDistanceExceeded,
                        1,
                        "a refused end-of-transaction lookback must increment lookbackDistanceExceeded in required mode",
                        {delta},
                    );
                },
            );
        },
    );
});
