/**
 * Tests end-of-transaction backfilling after the transaction's commit floor fell off the oplog and
 * the placement history at that floor was cleaned up.
 *
 * A multi-shard transaction writes to a sharded collection on both shards. Its commit is hung on
 * shard1, so shard0 writes its commit entry first. A stream opened before the transaction observes
 * the transaction and its 'endOfTransaction' event; the event's resume token is retained.
 *
 * While shard1 is hung, filler is written to shard0 with truncation frozen. Once the token is
 * captured, truncation is allowed to roll shard0's oplog past the transaction's commit floor and is
 * frozen again, so the oldest entry stays below the retained token. config.placementHistory is then
 * dropped and lazily reinitialized, so queries at the floor get only the approximate placement from
 * before the reinitialization. The commit floor is consequently unavailable for the backfill.
 *
 * A stream started at an operation time between the commit floor and the 'endOfTransaction' token
 * re-observes the accounting control record at that token and must backfill to the commit floor to
 * find both 'commitTransaction' entries. Since the floor is no longer in shard0's oplog, the rebuilt
 * scan cannot complete:
 *
 *  - 'showEndOfTransaction: "required"' fails with 'ChangeStreamHistoryLost'.
 *  - 'showEndOfTransaction: "whenAvailable"' fails with the same error once the rebuild is attempted.
 *
 * In contrast, a stream resumed from the retained endOfTransaction token already consumed the event
 * and does not need the lost floor. In both modes it must continue without replaying the
 * transaction's events or failing, and must deliver a later sentinel insert.
 *
 * @tags: [
 *   assumes_balancer_off,
 *   assumes_stable_shard_list,
 *   does_not_support_stepdowns,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   requires_fcv_91,
 *   requires_sharding,
 *   uses_change_streams,
 *   uses_multi_shard_transaction,
 *   uses_transactions,
 * ]
 */
import {withFailPoint} from "jstests/libs/fail_point_util.js";
import {afterEach, beforeEach, describe} from "jstests/libs/mochalite.js";
import {skipTestIfSizeBasedOplogTruncationDisabled} from "jstests/libs/oplog_truncation_util.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {
    collectUntil,
    forcePlacementHistoryInit,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {latestCapCommitEntry} from "jstests/libs/query/change_stream_end_of_transaction_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {extractUUIDFromObject} from "jstests/libs/uuid_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

// The showEndOfTransaction option needs the v2 reader and does not exist in multiversion binaries.
if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

// The test manipulates the internal config.placementHistory collection directly.
if (TestData.auth) {
    jsTest.log.info("Skipping: auth is enabled");
    quit();
}

describe("endOfTransaction backfill after the commit floor and its placement history were lost", function () {
    const dbName = jsTestName();
    const collName = "coll";
    const ns = dbName + "." + collName;

    let st;
    let mongos;

    beforeEach(function () {
        st = new ShardingTest({
            shards: 2,
            rs: {
                nodes: 1,
                oplogSize: 1,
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

        skipTestIfSizeBasedOplogTruncationDisabled(st.rs0.getPrimary(), () => st.stop());
        skipTestIfSizeBasedOplogTruncationDisabled(st.rs1.getPrimary(), () => st.stop());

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

        // Ensure the placement history has an entry for the watched collection before the
        // transaction commits, so the cleaner has something to remove at the commit floor.
        forcePlacementHistoryInit(st, ns);
    });

    afterEach(function () {
        st.stop();
    });

    // Reads from the primary's oplog, retrying if the cap maintainer truncates the entry the cursor
    // is positioned on while the oplog is rolling over.
    function oplogRead(replSet, read) {
        let value;
        assert.soon(() => {
            try {
                value = read(replSet.getPrimary().getDB("local").oplog.rs);
                return true;
            } catch (e) {
                if (e.code !== ErrorCodes.CappedPositionLost) {
                    throw e;
                }
                return false;
            }
        }, "timed out reading the oplog");
        return value;
    }

    function oldestOplogEntry(replSet) {
        return oplogRead(replSet, (oplog) => oplog.find().sort({$natural: 1}).limit(1).next().ts);
    }

    // Returns the timestamp following 'field' in a ChangeStreamHistoryLost message.
    function messageTimestamp(message, field) {
        const match = message.match(new RegExp(field + ": Timestamp\\((\\d+), (\\d+)\\)"));
        assert(match, `expected '${field}' in the failure message`, {message});
        return Timestamp(Number(match[1]), Number(match[2]));
    }

    function assertBackfillHistoryLost({error, floor, resumeTimestamp}) {
        assert(error, "expected the resumed stream to fail");
        assert.eq(
            ErrorCodes.ChangeStreamHistoryLost,
            error.code,
            "expected the resumed stream to fail with ChangeStreamHistoryLost",
            {error},
        );
        assert(
            error.message.includes("lookback: true"),
            "expected the failure to identify the scan as a lookback",
            {error},
        );
        const scanStart = messageTimestamp(error.message, "scanStartTimestamp");
        const reportedResume = messageTimestamp(error.message, "resumeTimestamp");
        assert.eq(
            0,
            bsonWoCompare(floor, scanStart),
            "expected the backfill to start at the transaction's commit floor",
            {floor, scanStart, error},
        );
        assert.gte(
            timestampCmp(reportedResume, resumeTimestamp),
            0,
            "expected the failure to report a resume point at or after the client's token",
            {resumeTimestamp, reportedResume, error},
        );
        assert.lt(
            timestampCmp(scanStart, reportedResume),
            0,
            "expected the backfill floor to precede the resume point",
            {scanStart, reportedResume},
        );
    }

    // Writes filler directly to a shard so that its oplog exceeds the size cap. Truncation is
    // frozen while the filler is written, so the entries written before the commit stay in the
    // oplog until the end-of-transaction resume token has been captured.
    function writeFiller(replSet, fillerId) {
        const filler = replSet.getPrimary().getDB(dbName).filler;
        const largeStr = "a".repeat(1024 * 1024);
        for (let i = 0; i < 8; i++) {
            assert.commandWorked(filler.insert({_id: fillerId + i, s: largeStr}));
        }
    }

    // Lets the cap maintainer roll the oplog past 'floor'. The caller freezes truncation again as
    // soon as this returns, so the oldest entry stays below the stream's resume point.
    function rollOplogPastFloor(replSet, truncationFp, floor) {
        truncationFp.off();
        assert.soon(
            () => timestampCmp(oldestOplogEntry(replSet), floor) > 0,
            "expected the oplog to roll past the commit floor",
        );
    }

    // Resumes from the retained endOfTransaction token after the floor is lost. The token's own
    // event is swallowed at resume, so the sentinel must be the only event delivered.
    function assertEotTokenResume({mode, token, sentinelId, replayedIds}) {
        const events = withChangeStreamTest(mongos.getDB(dbName), (cst) => {
            const cursor = cst.startWatchingChanges({
                pipeline: [{$changeStream: {resumeAfter: token, showEndOfTransaction: mode}}],
                collection: collName,
            });
            assert.commandWorked(
                mongos.getDB(dbName)[collName].insert({_id: sentinelId, shard: 0}),
            );
            return collectUntil(
                cst,
                cursor,
                (event) =>
                    event.operationType === "insert" &&
                    event.ns &&
                    event.ns.coll === collName &&
                    bsonWoCompare(event.documentKey._id, sentinelId) === 0,
                {msg: `did not observe sentinel ${sentinelId} after resuming from the EOT token`},
            );
        });
        const sentinelEvents = events.filter(
            (event) =>
                event.operationType === "insert" &&
                bsonWoCompare(event.documentKey._id, sentinelId) === 0,
        );
        assert.eq(1, sentinelEvents.length, "expected the sentinel to be delivered", {events});
        const replayed = events.filter(
            (event) =>
                event.operationType === "insert" &&
                replayedIds.some((id) => bsonWoCompare(event.documentKey._id, id) === 0),
        );
        assert.eq(0, replayed.length, "expected no transaction events to be replayed", {events});
        const eots = events.filter((event) => event.operationType === "endOfTransaction");
        assert.eq(0, eots.length, "expected the EOT token's own event to be swallowed", {events});
    }

    /**
     * Runs one scenario: captures the endOfTransaction cluster time and token, rolls shard0's oplog
     * past the commit floor and removes the placement history for that floor, then starts streams in
     * 'mode' both from a timestamp between the floor and the token and from the token itself.
     */
    function runScenario(mode) {
        const idBase = 100;
        const docOnShard0 = {_id: idBase, shard: -1};
        const docOnShard1 = {_id: idBase + 1, shard: 1};
        const shard0Primary = st.rs0.getPrimary();
        const shard1Primary = st.rs1.getPrimary();

        let floor;
        let eotTimestamp;
        let eotToken;
        let resumeTimestamp;
        let txnThread = null;
        let joined = false;

        const run = () => {
            try {
                // Freeze truncation until the resume token has been captured; otherwise rolling
                // the oplog would break the stream that observes the transaction.
                return withFailPoint(
                    shard0Primary,
                    "hangOplogCapMaintainerThread",
                    (truncationFp) => {
                        truncationFp.wait();

                        // Open the first stream before the transaction starts, so its commit floor
                        // is after the stream's start point and no backfill is needed yet.
                        const capturedEot = withChangeStreamTest(mongos.getDB(dbName), (cst) => {
                            const cursor = cst.startWatchingChanges({
                                pipeline: [
                                    {$changeStream: {showEndOfTransaction: "whenAvailable"}},
                                ],
                                collection: collName,
                            });

                            return withSession(
                                mongos,
                                (session) => {
                                    const sessionColl = session.getDatabase(dbName)[collName];
                                    session.startTransaction({writeConcern: {w: "majority"}});
                                    assert.commandWorked(sessionColl.insert(docOnShard0));
                                    assert.commandWorked(sessionColl.insert(docOnShard1));

                                    // Hang only this transaction's commit on shard1 until the
                                    // resume token has been captured.
                                    return withFailPoint(
                                        shard1Primary,
                                        "hangBeforeCommitingTxn",
                                        (commitFp) => {
                                            txnThread = new Thread(
                                                function runCommit(
                                                    mongosHost,
                                                    lsidIdString,
                                                    txnNumber,
                                                ) {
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
                                            txnThread.start();

                                            // shard0 is the coordinator and commits immediately;
                                            // shard1 is held by the fail point.
                                            const commitEntry = latestCapCommitEntry(st.shard0, ns);
                                            floor = commitEntry.o.commitTimestamp;
                                            assert(
                                                timestampCmp(floor, commitEntry.ts) <= 0,
                                                "expected the commit floor to be at or below the first commit",
                                                {floor, commitEntry},
                                            );

                                            // Fill shard0's oplog while shard1's prepared commit pins
                                            // its oplog. The filler entries predate shard1's commit
                                            // and will become the oldest surviving entries once
                                            // truncation is allowed below.
                                            writeFiller(st.rs0, 1000 * idBase);
                                            // Keep a small entry below the upcoming resume token.
                                            assert.commandWorked(
                                                shard0Primary.getDB(dbName).filler.insert({
                                                    _id: 1000 * idBase + 8,
                                                }),
                                            );

                                            // Let the cluster time advance well past the floor, so
                                            // the oldest entry left by the rollover is still below
                                            // shard1's upcoming commit entry (and hence below the
                                            // endOfTransaction resume token).
                                            assert.soon(() => {
                                                const clusterTime = shard1Primary.adminCommand({
                                                    ping: 1,
                                                }).$clusterTime.clusterTime;
                                                return (
                                                    clusterTime.getTime() - floor.getTime() >= 10
                                                );
                                            }, "expected cluster time to advance well past the commit floor");

                                            // Release the hung commit so its entry is written after
                                            // the filler.
                                            commitFp.off();
                                            txnThread.join();
                                            joined = true;
                                            const shard1Commit = latestCapCommitEntry(
                                                st.shard1,
                                                ns,
                                            );
                                            assert.gt(
                                                timestampCmp(shard1Commit.ts, commitEntry.ts),
                                                0,
                                                "expected both participants to write commit entries",
                                                {
                                                    shard0Commit: commitEntry.ts,
                                                    shard1Commit: shard1Commit.ts,
                                                },
                                            );

                                            const events = collectUntil(
                                                cst,
                                                cursor,
                                                (event) =>
                                                    event.operationType === "endOfTransaction",
                                                {msg: "did not observe the endOfTransaction event"},
                                            );
                                            const eot = events[events.length - 1];
                                            assert.eq(
                                                "endOfTransaction",
                                                eot.operationType,
                                                "expected an endOfTransaction event",
                                                {eot},
                                            );
                                            assert.lt(
                                                timestampCmp(floor, eot.clusterTime),
                                                0,
                                                "expected the commit floor to precede the endOfTransaction token",
                                                {floor, eot},
                                            );
                                            return {timestamp: eot.clusterTime, token: eot._id};
                                        },
                                        {data: {uuid: session.getSessionId().id}},
                                    );
                                },
                                {causalConsistency: false},
                            );
                        });
                        eotTimestamp = capturedEot.timestamp;
                        eotToken = capturedEot.token;

                        // Now that the token is captured, allow truncation to roll shard0's oplog
                        // past the floor, then freeze it again for the rest of the scenario.
                        rollOplogPastFloor(st.rs0, truncationFp, floor);
                        return withFailPoint(
                            shard0Primary,
                            "hangOplogCapMaintainerThread",
                            (refreezeFp) => {
                                refreezeFp.wait();

                                // The floor fell off shard0's oplog, while the resume point is still
                                // contained in both oplogs so the main scan can start at the token.
                                const shard0Oldest = oldestOplogEntry(st.rs0);
                                const shard1Oldest = oldestOplogEntry(st.rs1);
                                assert.gt(
                                    timestampCmp(shard0Oldest, floor),
                                    0,
                                    "expected the commit floor to have fallen off shard0's oplog",
                                    {shard0Oldest, floor},
                                );
                                assert.lt(
                                    timestampCmp(shard0Oldest, eotTimestamp),
                                    0,
                                    "expected a usable start point below the endOfTransaction token",
                                    {shard0Oldest, eotTimestamp},
                                );
                                assert.lte(
                                    timestampCmp(shard1Oldest, shard0Oldest),
                                    0,
                                    "expected shard1's oplog to contain the start point",
                                    {shard1Oldest, shard0Oldest},
                                );
                                resumeTimestamp = shard0Oldest;

                                // Drop the placement history and force its lazy reinitialization.
                                // The new initialization marker is after the floor, so the placement
                                // at the floor is only available as the approximate "dawn of time"
                                // placement, not as a real entry.
                                const configPrimary = st.configRS.getPrimary();
                                assert.commandWorked(
                                    configPrimary
                                        .getDB("config")
                                        .runCommand({drop: "placementHistory"}),
                                );
                                const reinitTime = forcePlacementHistoryInit(st, ns);
                                assert(
                                    timestampCmp(reinitTime, floor) > 0,
                                    "expected the placement history to be reinitialized after the commit floor",
                                    {reinitTime, floor},
                                );
                                const placementHistory =
                                    configPrimary.getDB("config").placementHistory;
                                const marker = placementHistory.findOne({nss: "", shards: []});
                                assert(
                                    marker && timestampCmp(marker.timestamp, floor) > 0,
                                    "expected the placement history to have no accurate data at the commit floor",
                                    {marker, floor},
                                );
                                // A query at the floor must be answered with the approximate placement
                                // from the "dawn of time" marker, not with an accurate placement entry.
                                const dawnOfTime = placementHistory.findOne({
                                    nss: "",
                                    timestamp: Timestamp(0, 1),
                                });
                                const atFloor = assert.commandWorked(
                                    configPrimary.adminCommand({
                                        _configsvrGetHistoricalPlacement: ns,
                                        at: floor,
                                        ignoreRemovedShards: false,
                                        checkIfPointInTimeIsInFuture: false,
                                    }),
                                );
                                assert.sameMembers(
                                    atFloor.historicalPlacement.shards,
                                    dawnOfTime.shards,
                                    "expected the placement at the floor to be approximate",
                                    undefined,
                                    {atFloor, dawnOfTime},
                                );

                                // Resuming from the emitted token must not need the lost floor: the
                                // transaction was already consumed, so only the sentinel is delivered.
                                assertEotTokenResume({
                                    mode,
                                    token: eotToken,
                                    sentinelId: idBase + 2,
                                    replayedIds: [docOnShard0._id, docOnShard1._id],
                                });

                                // Start at the oldest surviving shard0 entry, which is after the

                                // floor but below the endOfTransaction token. The accounting control
                                // event at that token triggers a backfill from the lost floor.
                                const result = withChangeStreamTest(mongos.getDB(dbName), (cst) => {
                                    const cursor = cst.startWatchingChanges({
                                        pipeline: [
                                            {
                                                $changeStream: {
                                                    showEndOfTransaction: mode,
                                                    startAtOperationTime: resumeTimestamp,
                                                },
                                            },
                                        ],
                                        collection: collName,
                                    });
                                    const events = [];
                                    let error = null;
                                    assert.soon(() => {
                                        try {
                                            cst.getNextBatch(cursor);
                                            events.push(...(cursor.nextBatch ?? cursor.firstBatch));
                                            return false;
                                        } catch (e) {
                                            error = e;
                                            return true;
                                        }
                                    }, "expected the resumed change stream to fail");
                                    return {error, events};
                                });
                                return {...result, floor, resumeTimestamp};
                            },
                        );
                    },
                );
            } finally {
                if (txnThread && !joined) {
                    txnThread.join();
                }
            }
        };

        return runWithParamsAllNonConfigNodes(
            mongos.getDB("admin"),
            {allowEndOfTransaction: true},
            run,
        );
    }

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "fails in 'required' mode when the backfill floor lost its oplog entries and placement history",
        function () {
            assertBackfillHistoryLost(runScenario("required"));
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "fails in 'whenAvailable' mode when the backfill floor lost its oplog entries and placement history",
        function () {
            assertBackfillHistoryLost(runScenario("whenAvailable"));
        },
    );
});
