/**
 * Tests that change stream events for CRUD events in distributed transactions contain the
 * 'commitTimestamp' field.
 *
 * @tags: [
 *   requires_sharding,
 *   requires_fcv_90,
 *   uses_change_streams,
 *   uses_multi_shard_transaction,
 *   uses_transactions,
 *   assumes_stable_shard_list,
 *   featureFlagChangeStreamReaderV2,
 * ]
 */

import {withTxnAndAutoRetryOnMongos} from "jstests/libs/auto_retry_transaction_in_sharding.js";
import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {
    assertChangeStreamEventEq,
    isEndOfTransactionUsable,
    withChangeStreamTest,
    withSession,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {isTimestamp} from "jstests/libs/timestamp_util.js";
import {setParametersOnAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

// Pads a key with leading zeros so we can sort it by numeric (chronologic) order.
function padKey(value, length = 4) {
    const s = String(value);
    return "0".repeat(length - s.length) + s;
}

function assertNextEvents(cst, cursor, expectedEvents, expectCommitTimestamp) {
    assert(expectedEvents.length);

    // Fetch as many events as expected.
    const actualEvents = cst.getNextChanges(cursor, expectedEvents.length);
    assert.eq(expectedEvents.length, actualEvents.length, "expecting equal number of events");

    // Sort actual events by operationType, then documentKey.
    // This is necessary because in a multi-shard transactions, there is no guaranteed order between
    // the operations on different shards. 'endOfTransaction' must always be the final event. An
    // update operation for a shard key change consists of a 'delete' event on one shard and an
    // 'insert' event on another shard. These can appear in non-deterministic order, and we sort
    // them deterministically here.
    actualEvents.sort((l, r) => {
        const opOrders = ["insert", "delete", "endOfTransaction"];
        const lIndex = opOrders.indexOf(l.operationType);
        const rIndex = opOrders.indexOf(r.operationType);
        if (lIndex !== rIndex) {
            return lIndex < rIndex ? -1 : 1;
        }
        assert(l.documentKey._id !== r.documentKey._id);
        return l.documentKey._id < r.documentKey._id ? -1 : 1;
    });

    let commitTimestamp = null;
    for (let i = 0; i < expectedEvents.length; ++i) {
        const changeDoc = actualEvents[i];
        assertChangeStreamEventEq(changeDoc, expectedEvents[i]);
        if (!expectCommitTimestamp || changeDoc.operationType === "endOfTransaction") {
            continue;
        }
        assert(
            changeDoc.hasOwnProperty("commitTimestamp"),
            "expecting doc to have a 'commitTimestamp' field",
            {
                changeDoc,
            },
        );
        assert(
            isTimestamp(changeDoc["commitTimestamp"]),
            "expecting 'commitTimestamp' field to be a timestamp",
            {
                changeDoc,
            },
        );
        if (commitTimestamp === null) {
            commitTimestamp = changeDoc.commitTimestamp;
        } else {
            assert.eq(
                commitTimestamp,
                changeDoc["commitTimestamp"],
                "expecting equal commitTimestamps",
                {
                    commitTimestamp,
                    changeDoc,
                },
            );
        }

        // Commit timestamp must be before clusterTime.
        assert(
            timestampCmp(commitTimestamp, changeDoc.clusterTime) < 0,
            "expecting commitTimestamp to be before clusterTime",
            {commitTimestamp, changeDoc},
        );
    }
    cst.assertNoChange(cursor);
}

describe("commitTimestamp on change stream events for CRUD events in distributed transactions", function () {
    const collName = "change_stream_commit_timestamp";
    const ns = {
        db: jsTestName(),
        coll: collName,
    };

    let st;
    let db;
    let endOfTransactionUsable;

    before(function () {
        // TODO SERVER-140361: The v1 change stream reader emits legacy endOfTransaction events only when the flag 'featureFlagEndOfTransactionChangeEvent' is on. The test expects the current format, so the flag is off here.
        st = new ShardingTest({
            shards: 2,
            rs: {
                nodes: 1,
                setParameter: {
                    writePeriodicNoops: true,
                    periodicNoopIntervalSecs: 1,
                    featureFlagEndOfTransactionChangeEvent: false,
                },
            },
            other: {
                // The whole-db stream below is upconverted to a whole-cluster stream by the
                // whole-cluster passthrough, which reads the config server. Periodic noops advance
                // the config server's high water mark, so that cursor does not stall.
                configOptions: {
                    setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
                },
            },
        });

        // Create database with a sharded collection (2 shards).
        db = st.s.getDB(jsTestName());
        assert.commandWorked(
            db.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
        );

        // Whether the endOfTransaction event is produced. When the new synthesis feature is not
        // usable, the test still runs and simply does not expect the extra event.
        endOfTransactionUsable = isEndOfTransactionUsable(db);

        // The write path only records the end-of-transaction accounting metadata in the oplog when
        // 'allowEndOfTransaction' is set, and that metadata is what the endOfTransaction event is
        // synthesized from. Keep it enabled for the whole test when the feature is usable, so that
        // every transaction's commit is eligible. The test starts and stops its own cluster, so
        // there is no need to restore the parameter afterwards.
        if (endOfTransactionUsable) {
            setParametersOnAllNonConfigNodes(db.getMongo(), {allowEndOfTransaction: true});
        }

        assertDropAndRecreateCollection(db, collName);
        const kNsName = jsTestName() + "." + collName;

        // Shard and split the collection.
        assert.commandWorked(st.s0.adminCommand({shardCollection: kNsName, key: {shard: 1}}));
        assert.commandWorked(st.s0.adminCommand({split: kNsName, middle: {shard: 0}}));
        assert.commandWorked(
            st.s0.adminCommand({moveChunk: kNsName, find: {shard: -1}, to: st["shard0"].shardName}),
        );
        assert.commandWorked(
            st.s0.adminCommand({moveChunk: kNsName, find: {shard: 1}, to: st["shard1"].shardName}),
        );
    });

    after(function () {
        if (st) {
            st.stop();
        }
    });

    it("includes commitTimestamp on the events of each distributed transaction", function () {
        // Document ids used by the scenarios below, defined once so that the writes and the
        // expected events cannot drift apart.
        const sameShardIdPrefix = "single-same-";
        const diffShardDoc1 = {_id: "single-diff-1", shard: -1};
        const diffShardDoc2 = {_id: "single-diff-2", shard: 1};
        const shardKeyDoc = {_id: "shard-key-1", shard: 1};
        const batchIdPrefix = "batch-";

        withChangeStreamTest(db, (cst) => {
            // Create changestream on the target database. Opt the stream in to endOfTransaction
            // events only when the feature is usable; "whenAvailable" so that the non-transactional
            // writes below cannot cause a failure.
            const cursor = cst.startWatchingChanges({
                pipeline: [
                    {
                        $changeStream: {
                            showExpandedEvents: true,
                            showCommitTimestamp: true,
                            ...(endOfTransactionUsable
                                ? {showEndOfTransaction: "whenAvailable"}
                                : {}),
                        },
                    },
                ],
                collection: 1,
            });

            const sessionOptions = {
                causalConsistency: true,
            };

            const txnOpts = {
                writeConcern: {w: "majority"},
            };

            let expectedEvents;

            // Transaction with two individual inserts on the same shard.
            jsTestLog("Testing individual operations in transaction - same shard");
            withSession(
                db.getMongo(),
                (session) => {
                    const sessionColl = session.getDatabase(jsTestName())[collName];
                    withTxnAndAutoRetryOnMongos(
                        session,
                        () => {
                            expectedEvents = [];
                            for (let i = 0; i < 10; ++i) {
                                const doc = {_id: sameShardIdPrefix + padKey(i), shard: -1};
                                assert.commandWorked(sessionColl.insert(doc));
                                expectedEvents.push({
                                    operationType: "insert",
                                    ns,
                                    documentKey: doc,
                                    fullDocument: doc,
                                });
                            }
                            if (endOfTransactionUsable) {
                                expectedEvents.push({operationType: "endOfTransaction"});
                            }
                        },
                        txnOpts,
                    );
                },
                sessionOptions,
            );
            assertNextEvents(cst, cursor, expectedEvents, false /* expectCommitTimestamp */);

            // Transaction with two individual inserts on different shards.
            jsTestLog("Testing individual operations in transaction - different shards");
            withSession(
                db.getMongo(),
                (session) => {
                    const sessionColl = session.getDatabase(jsTestName())[collName];
                    withTxnAndAutoRetryOnMongos(
                        session,
                        () => {
                            assert.commandWorked(sessionColl.insert(diffShardDoc1));
                            assert.commandWorked(sessionColl.insert(diffShardDoc2));
                            assert.commandWorked(sessionColl.remove(diffShardDoc1));
                        },
                        txnOpts,
                    );
                },
                sessionOptions,
            );

            expectedEvents = [
                {
                    operationType: "insert",
                    ns,
                    documentKey: diffShardDoc1,
                    fullDocument: diffShardDoc1,
                },
                {
                    operationType: "insert",
                    ns,
                    documentKey: diffShardDoc2,
                    fullDocument: diffShardDoc2,
                },
                {operationType: "delete", ns, documentKey: diffShardDoc1},
            ];
            if (endOfTransactionUsable) {
                expectedEvents.push({operationType: "endOfTransaction"});
            }
            assertNextEvents(cst, cursor, expectedEvents, false /* expectCommitTimestamp */);

            // Shard key change.
            jsTestLog("Testing shard key change");
            // Insert the target document before the transaction, because inserting & updating the
            // document in the same transaction would be merged into a single insert.
            assert.commandWorked(db[collName].insert(shardKeyDoc));
            expectedEvents = [
                {
                    operationType: "insert",
                    ns,
                    documentKey: shardKeyDoc,
                    fullDocument: shardKeyDoc,
                },
            ];
            assertNextEvents(cst, cursor, expectedEvents, false /* expectCommitTimestamp */);

            withSession(
                db.getMongo(),
                (session) => {
                    const sessionColl = session.getDatabase(jsTestName())[collName];
                    withTxnAndAutoRetryOnMongos(
                        session,
                        () => {
                            expectedEvents = [
                                {
                                    operationType: "insert",
                                    ns,
                                    documentKey: {_id: shardKeyDoc._id, shard: -1},
                                    fullDocument: {_id: shardKeyDoc._id, shard: -1, updated: 1},
                                },
                                {
                                    operationType: "delete",
                                    ns,
                                    documentKey: shardKeyDoc,
                                },
                            ];
                            assert.commandWorked(
                                sessionColl.update(shardKeyDoc, {$set: {shard: -1, updated: 1}}),
                            );
                            if (endOfTransactionUsable) {
                                expectedEvents.push({operationType: "endOfTransaction"});
                            }
                        },
                        txnOpts,
                    );
                },
                sessionOptions,
            );
            assertNextEvents(cst, cursor, expectedEvents, true /* expectCommitTimestamp */);

            // Transaction with batch inserts on different shards.
            jsTestLog("Testing batch inserts in transaction");
            withSession(
                db.getMongo(),
                (session) => {
                    const sessionColl = session.getDatabase(jsTestName())[collName];
                    withTxnAndAutoRetryOnMongos(
                        session,
                        () => {
                            expectedEvents = [];
                            let docs = [];
                            for (let i = 0; i < 20; ++i) {
                                const doc = {
                                    _id: batchIdPrefix + padKey(i),
                                    shard: i < 10 ? -1 : 1,
                                };
                                docs.push(doc);
                                expectedEvents.push({
                                    operationType: "insert",
                                    ns,
                                    documentKey: doc,
                                    fullDocument: doc,
                                });
                                if (docs.length === 10) {
                                    assert.commandWorked(sessionColl.insert(docs, {ordered: true}));
                                    docs = [];
                                }
                            }
                            if (endOfTransactionUsable) {
                                expectedEvents.push({operationType: "endOfTransaction"});
                            }
                        },
                        txnOpts,
                    );
                },
                sessionOptions,
            );
            assertNextEvents(cst, cursor, expectedEvents, true /* expectCommitTimestamp */);
        });
    });
});
