/**
 * Verifies that a change stream resumed with a backfill that already covers a transaction's commit
 * floor does not synthesize its endOfTransaction event from the first accounting record it sees.
 *
 * The test commits a multi-shard transaction whose participant commit entries can share a timestamp,
 * making the emitted endOfTransaction token match both accounting records. The router then resumes
 * from that token with a synthetic backfill point at the transaction's commit floor. Both accounting
 * records fall inside the scan, so the router must aggregate them before emitting one event.
 *
 * The 'allowClientBackfillingStartAtOperationTime' fail point injects the backfill point; production
 * sets it only while transparently rebuilding a stream.
 *
 * @tags: [
 *   assumes_stable_shard_list,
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

import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {ServerStatusMetrics} from "jstests/libs/query/change_stream_metrics_util.js";
import {
    latestCapCommitEntry,
    releaseHungCommit,
    waitForHungCommit,
} from "jstests/libs/query/change_stream_end_of_transaction_util.js";
import {
    collectUntilSentinel,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("endOfTransaction covered rebuild aggregation state", function () {
    const dbName = jsTestName();
    const collName = "coll";

    before(function () {
        const eotParams = isShowEndOfTransactionChangeStreamOptionAvailable()
            ? {allowEndOfTransaction: true}
            : {};
        this.st = new ShardingTest({
            shards: 2,
            rs: {
                nodes: 1,
                setParameter: {
                    ...eotParams,
                    writePeriodicNoops: true,
                    periodicNoopIntervalSecs: 1,
                },
            },
            other: {mongosOptions: {setParameter: {...eotParams}}},
        });
        this.st.stopBalancer();
        this.db = this.st.s.getDB(dbName);
        assert.commandWorked(this.db.createCollection(collName));
        this.st.shardColl(this.db[collName], {_id: 1}, {_id: 10}, {_id: 10});
    });

    after(function () {
        this.st.stop();
    });

    itWhenEndOfTransactionIsUsable(
        () => this.db,
        "keeps aggregation state until the later participant completes the transaction",
        function () {
            const st = this.st;
            const db = this.db;
            const coll = db[collName];
            const collKey = dbName + "." + collName;
            let txnThread = null;

            runWithParamsAllNonConfigNodes(
                st.s.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    try {
                        withChangeStreamTest(st.s.getDB(dbName), (cst) => {
                            const cursor = cst.startWatchingChanges({
                                pipeline: [
                                    {
                                        $changeStream: {
                                            showEndOfTransaction: "required",
                                            showExpandedEvents: true,
                                            showCommitTimestamp: true,
                                        },
                                    },
                                ],
                                collection: collName,
                            });

                            txnThread = new Thread(
                                function (mongosHost, shardHost, dbName, collName, withSession) {
                                    const conn = new Mongo(mongosHost);
                                    withSession(
                                        conn,
                                        (session) => {
                                            assert.commandWorked(
                                                new Mongo(shardHost).getDB("admin").runCommand({
                                                    configureFailPoint: "hangBeforeCommitingTxn",
                                                    mode: "alwaysOn",
                                                    data: {uuid: session.getSessionId().id},
                                                }),
                                            );
                                            session.startTransaction({
                                                readConcern: {level: "snapshot"},
                                                writeConcern: {w: "majority"},
                                            });
                                            const sessionColl = session
                                                .getDatabase(dbName)
                                                .getCollection(collName);
                                            assert.commandWorked(sessionColl.insertOne({_id: 1}));
                                            assert.commandWorked(sessionColl.insertOne({_id: 11}));
                                            assert.commandWorked(
                                                session.commitTransaction_forTesting(),
                                            );
                                        },
                                        {causalConsistency: false},
                                    );
                                },
                                st.s.host,
                                st.shard0.host,
                                dbName,
                                collName,
                                withSession,
                            );
                            txnThread.start();
                            waitForHungCommit(st.shard0);
                            releaseHungCommit(st.shard0);
                            const joinedThread = txnThread;
                            txnThread = null;
                            joinedThread.join();

                            assert.commandWorked(coll.insertOne({_id: 21}));
                            const events = collectUntilSentinel(cst, cursor, collName, 21);
                            const eotEvents = events.filter(
                                (event) => event.operationType === "endOfTransaction",
                            );
                            assert.eq(1, eotEvents.length, {events});
                            const eotToken = eotEvents[0]._id;

                            const earlyEntry = latestCapCommitEntry(st.shard1, collKey);
                            const lateEntry = latestCapCommitEntry(st.shard0, collKey);
                            assert.lte(timestampCmp(earlyEntry.ts, lateEntry.ts), 0, {
                                earlyEntry,
                                lateEntry,
                            });
                            const sameTimestamp = timestampCmp(earlyEntry.ts, lateEntry.ts) === 0;

                            const failPoints = [st.s, st.shard0, st.shard1].map((conn) =>
                                configureFailPoint(
                                    conn,
                                    "allowClientBackfillingStartAtOperationTime",
                                ),
                            );
                            try {
                                const eotMetrics = ServerStatusMetrics.withServerStatusMetrics(
                                    st.s.getDB(dbName),
                                    () => {
                                        withChangeStreamTest(st.s.getDB(dbName), (resumeCst) => {
                                            const resumeCursor = resumeCst.startWatchingChanges({
                                                pipeline: [
                                                    {
                                                        $changeStream: {
                                                            resumeAfter: eotToken,
                                                            backfillingStartAtOperationTime:
                                                                earlyEntry.o.commitTimestamp,
                                                            showEndOfTransaction: "required",
                                                            showExpandedEvents: true,
                                                            showCommitTimestamp: true,
                                                        },
                                                    },
                                                ],
                                                collection: collName,
                                            });
                                            assert.commandWorked(coll.insertOne({_id: 31}));
                                            sleep(1000);
                                            assert.commandWorked(coll.insertOne({_id: 41}));
                                            collectUntilSentinel(
                                                resumeCst,
                                                resumeCursor,
                                                collName,
                                                41,
                                            );
                                        });
                                    },
                                );
                                const delta =
                                    ServerStatusMetrics.extractEndOfTransactionDelta(eotMetrics);
                                if (sameTimestamp) {
                                    assert.eq(1, delta.emitted, {delta});
                                } else {
                                    assert.gte(delta.emitted, 1, {delta});
                                }
                                assert.eq(0, delta.tracked, {delta});
                                assert.eq(0, delta.evictedEntries, {delta});
                            } finally {
                                failPoints.forEach((failPoint) => failPoint.off());
                            }
                        });
                    } finally {
                        if (txnThread) {
                            releaseHungCommit(st.shard0);
                            txnThread.join();
                        }
                    }
                },
            );
        },
    );
});
