/**
 * Confirms that a change stream rebuilt to scan the oplog from before its resume point (as the
 * router does for an end-of-transaction lookback) does not emit a synthesized 'endOfTransaction'
 * event for a transaction that completed before the resume point.
 *
 * The internal 'backfillingStartAtOperationTime' field is normally set only by the router's
 * transparent rebuild. The 'allowClientBackfillingStartAtOperationTime' fail point lets a test set
 * it directly, so the stream scans from an earlier point than its resume point. A coordinated
 * transaction that committed entirely within that range is re-read by the scan; its accounting
 * records would drive the router to synthesize an 'endOfTransaction' event whose resume token sorts
 * before the stream's resume point. The stream must not emit that event, because the transaction
 * completed before the resume point and was already delivered to the consumer.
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

import {withTxnAndAutoRetryOnMongos} from "jstests/libs/auto_retry_transaction_in_sharding.js";
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {
    collectUntilSentinel,
    getBackfillFloorAfterPlacementHistoryInit,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
    waitForClusterTime,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

// Skip before starting the cluster in configurations that cannot run this test: implicit v1 change
// streams (the 'showEndOfTransaction' option needs the v2 reader) and multiversion suites (the
// option does not exist on every binary). Whether the feature flag is enabled on all nodes can
// only be checked once the cluster is up; see the 'isEndOfTransactionUsable' check below.
if (TestData.implicitChangeStreamV1 || !isShowEndOfTransactionChangeStreamOptionAvailable()) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("change stream backfill does not emit a stale endOfTransaction", function () {
    const dbName = jsTestName(); // pinned to shard0, holds the watched collection
    const dbNameB = jsTestName() + "_b"; // pinned to shard1
    const collName = "coll";
    const collNameB = "coll_b";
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
            mongos.adminCommand({enableSharding: dbNameB, primaryShard: st.shard1.shardName}),
        );

        // Pre-create the collections so the transaction writes into existing collections rather
        // than implicitly creating them, which is not allowed in distributed transactions.
        assert.commandWorked(mongos.getDB(dbName).getCollection(collName).insertOne({_id: 0}));
        assert.commandWorked(mongos.getDB(dbNameB).getCollection(collNameB).insertOne({_id: 0}));
    });

    after(function () {
        st.stop();
    });

    // Synthetic: the backfill floor is injected by the test-only
    // 'allowClientBackfillingStartAtOperationTime' fail point, not a production EOT commitTimestamp.
    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbName),
        "does not emit a synthesized endOfTransaction below the resume point",
        function () {
            runWithParamsAllNonConfigNodes(
                mongos.getDB("admin"),
                {allowEndOfTransaction: true},
                () => {
                    const backfillFrom = getBackfillFloorAfterPlacementHistoryInit(
                        st,
                        mongos.getDB("admin"),
                        `${dbName}.init`,
                    );

                    // Run a coordinated transaction that writes the watched collection on shard0
                    // and a collection pinned to shard1, so it commits through two-phase commit.
                    // Shard0's commit entry carries the accounting metadata for the watched
                    // collection, so the router treats shard0's record as the transaction's
                    // completing record for the stream.
                    withSession(mongos, (session) => {
                        withTxnAndAutoRetryOnMongos(
                            session,
                            () => {
                                assert.commandWorked(
                                    session
                                        .getDatabase(dbName)
                                        .getCollection(collName)
                                        .insertOne({_id: 42}),
                                );
                                assert.commandWorked(
                                    session
                                        .getDatabase(dbNameB)
                                        .getCollection(collNameB)
                                        .insertOne({_id: 42}),
                                );
                            },
                            {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}},
                        );
                    });

                    // The transaction completed before T0: its commit entry (and thus the
                    // synthesized event's resume token) sorts before the stream's resume point.
                    // 'waitForClusterTime' returns a time strictly after the transaction's commit
                    // entry (whose cluster time would otherwise equal the current cluster time) and
                    // waits until the config server has passed it, so it is not a future start time.
                    const t0 = waitForClusterTime(mongos.getDB(dbName), st);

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
                                            // Force the stream to scan from before the transaction, so
                                            // its accounting records are re-read even though it
                                            // committed before the resume point.
                                            backfillingStartAtOperationTime: backfillFrom,
                                            showEndOfTransaction: "whenAvailable",
                                        },
                                    },
                                ],
                                collection: collName,
                            });

                            // Bound the stream after the backfill scan.
                            assert.commandWorked(
                                mongos
                                    .getDB(dbName)
                                    .getCollection(collName)
                                    .insertOne({_id: sentinelId}),
                            );

                            // Consume up to the sentinel. The stream must not re-emit the
                            // transaction's event as a synthesized endOfTransaction.
                            const events = collectUntilSentinel(cst, cursor, collName, sentinelId);
                            for (const event of events) {
                                assert.neq(
                                    event.operationType,
                                    "endOfTransaction",
                                    "the stream emitted a synthesized endOfTransaction for a transaction that completed before the resume point",
                                    {event},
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
