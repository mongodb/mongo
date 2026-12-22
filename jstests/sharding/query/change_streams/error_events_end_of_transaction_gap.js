/**
 * Tests that, on a v2 stream opted in with 'showErrorsAsEvents' and 'showEndOfTransaction', a
 * filtered-token gap is followed by exactly one synthesized endOfTransaction event when that is the
 * first event which survives the filter, on a router, and that endOfTransaction events are never
 * converted into error events.
 *
 * @tags: [
 *   assumes_stable_shard_list,
 *   featureFlagChangeStreamEmitErrorEvents,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   requires_fcv_91,
 *   requires_sharding,
 *   uses_change_streams,
 *   uses_end_of_transaction_events,
 *   uses_multi_shard_transaction,
 *   uses_transactions,
 * ]
 */
import {withTxnAndAutoRetryOnMongos} from "jstests/libs/auto_retry_transaction_in_sharding.js";
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    assertUserPipelineErrorEvent,
    advanceClusterTime,
    ChangeStreamTest,
    kFailingUserStageError,
    kFailingUserStagePipelines,
    kKeepOnRouter,
    withSession,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

const collName = "coll";
const kOptions = {
    version: "v2",
    showEndOfTransaction: "whenAvailable",
    showExpandedEvents: true,
    showCommitTimestamp: true,
};

describe("An opted-in change stream with endOfTransaction events", function () {
    let st;
    let mongos;
    let dbA;
    let dbNames;
    let coll;
    let cst;
    let nextId = 100;
    // The transaction's insert, its endOfTransaction event, then the update after it.
    let events;

    before(function () {
        // Noops are off, so that nothing advances the high water mark past the hidden token before
        // the first event which survives the filter is read.
        st = new ShardingTest({
            shards: 2,
            rs: {nodes: 1, setParameter: {writePeriodicNoops: false}},
            other: {configOptions: {setParameter: {writePeriodicNoops: false}}},
        });
        skipTestIfErrorsAsEventsDisabled(st.s, () => st.stop());
        st.stopBalancer();
        mongos = st.s;
        // Each database is pinned to a different shard, so a transaction writing to both commits
        // through two-phase commit.
        dbNames = [jsTestName() + "_a", jsTestName() + "_b"];
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbNames[0], primaryShard: st.shard0.shardName}),
        );
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbNames[1], primaryShard: st.shard1.shardName}),
        );
        dbA = mongos.getDB(dbNames[0]);
        coll = dbA.getCollection(collName);
        for (const dbName of dbNames) {
            assert.commandWorked(mongos.getDB(dbName).getCollection(collName).insertOne({_id: 0}));
        }

        const startAtOperationTime = dbA.runCommand({hello: 1}).operationTime;
        runWithParamsAllNonConfigNodes(mongos.getDB("admin"), {allowEndOfTransaction: true}, () => {
            withSession(mongos, (session) => {
                withTxnAndAutoRetryOnMongos(
                    session,
                    () => {
                        for (const dbName of dbNames) {
                            assert.commandWorked(
                                session
                                    .getDatabase(dbName)
                                    .getCollection(collName)
                                    .insertOne({_id: 1}),
                            );
                        }
                    },
                    {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}},
                );
            });
        });
        assert.commandWorked(coll.updateOne({_id: 0}, {$set: {x: 1}}));
        // With noops off, a stream across both shards only returns the update once every shard has
        // moved past it. Write a no-op to every shard, so the read below does not wait for something
        // else to.
        advanceClusterTime(mongos.getDB("admin"));

        const readCst = new ChangeStreamTest(dbA);
        const reference = readCst.startWatchingChanges({
            pipeline: [{$changeStream: {...kOptions, startAtOperationTime}}],
            collection: coll,
            aggregateOptions: {cursor: {batchSize: 0}},
        });
        events = readCst.getNextChanges(reference, 3);
        readCst.cleanUp();
        assert.eq(
            events.map((e) => e.operationType),
            ["insert", "endOfTransaction", "update"],
            events,
        );
    });

    beforeEach(function () {
        cst = new ChangeStreamTest(dbA);
    });

    afterEach(function () {
        cst.cleanUp();
    });

    after(function () {
        st.stop();
    });

    it("returns one gap, then exactly one endOfTransaction event", function () {
        // Resume from the insert, which the filter hides: the first surviving event is the
        // synthesized endOfTransaction.
        const cursor = cst.startWatchingChanges({
            pipeline: [
                {
                    $changeStream: {
                        ...kOptions,
                        showErrorsAsEvents: true,
                        resumeAfter: events[0]._id,
                    },
                },
                {$match: {operationType: {$ne: "insert"}}},
            ],
            collection: coll,
            aggregateOptions: {cursor: {batchSize: 0}},
        });
        const results = cst.getNextChanges(cursor, 3);
        assert.eq(
            results.map((e) => e.operationType),
            ["error", "endOfTransaction", "update"],
            results,
        );
        assert.eq(results[0]._id, events[0]._id, results[0]);
        assert.eq(results[1]._id, events[1]._id, results[1]);
    });

    // Commits a cross-shard transaction which inserts {_id, name} into both databases.
    function commitCrossShardTransaction(id, name) {
        runWithParamsAllNonConfigNodes(mongos.getDB("admin"), {allowEndOfTransaction: true}, () => {
            withSession(mongos, (session) => {
                withTxnAndAutoRetryOnMongos(
                    session,
                    () => {
                        for (const dbName of dbNames) {
                            assert.commandWorked(
                                session
                                    .getDatabase(dbName)
                                    .getCollection(collName)
                                    .insertOne({_id: id, name}),
                            );
                        }
                    },
                    {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}},
                );
            });
        });
    }

    // Opens a stream with an empty first batch, so that every result is read with a getMore.
    function open(pipeline, options) {
        return cst.startWatchingChanges({
            pipeline: [{$changeStream: {...kOptions, ...options}}, ...pipeline],
            collection: coll,
            aggregateOptions: {cursor: {batchSize: 0}},
        });
    }

    // The stages of 'kFailingUserStagePipelines' fail on an event whose 'fullDocument.name' is a
    // string, which only the transaction's insert has. This stage fails on the endOfTransaction
    // event instead.
    const kFailingOnEndOfTransaction = [
        {
            $addFields: {
                sz: {
                    $cond: [
                        {$eq: ["$operationType", "endOfTransaction"]},
                        {$bsonSize: "$operationType"},
                        1,
                    ],
                },
            },
        },
    ];

    it("returns the endOfTransaction event unchanged", function () {
        const control = open([], {});
        const optedIn = open([], {showErrorsAsEvents: true});
        commitCrossShardTransaction(nextId++, {});
        const [controlInsert, controlEnd] = cst.getNextChanges(control, 2);
        const [insert, end] = cst.getNextChanges(optedIn, 2);
        assert.eq(end.operationType, "endOfTransaction", end);
        assert.eq([insert, end], [controlInsert, controlEnd]);
    });

    it("converts a failure on the transaction's insert, and returns the endOfTransaction event unchanged", function () {
        const control = open([], {});
        const optedIn = open(kFailingUserStagePipelines.addFields, {showErrorsAsEvents: true});
        commitCrossShardTransaction(nextId++, "fails");
        const [controlInsert, controlEnd] = cst.getNextChanges(control, 2);
        const [errorEvent, end] = cst.getNextChanges(optedIn, 2);
        assertUserPipelineErrorEvent(errorEvent, controlInsert, {code: kFailingUserStageError});
        // The failing stage adds a field to the event, so the events are compared by their tokens.
        assert.eq(end.operationType, "endOfTransaction", end);
        assert.eq(end._id, controlEnd._id, end);
    });

    it("does not convert a failure on the endOfTransaction event into an error event", function () {
        const optedIn = open(kFailingOnEndOfTransaction, {showErrorsAsEvents: true});
        commitCrossShardTransaction(nextId++, {});
        // The insert is returned, and the failure on the endOfTransaction event closes the stream
        // with the original error, as it does for a stream which is not opted in.
        assert.throwsWithCode(() => cst.getNextChanges(optedIn, 2), kFailingUserStageError);
    });

    // The same failing stage as above, but run on the router: only a stage after the optimization
    // barrier does.
    it("does not convert a failure of a router stage on the endOfTransaction event into an error event", function () {
        const optedIn = open([kKeepOnRouter, ...kFailingOnEndOfTransaction], {
            showErrorsAsEvents: true,
        });
        commitCrossShardTransaction(nextId++, {});
        // The insert is returned, and the failure on the endOfTransaction event closes the stream
        // with the original error, as it does on a shard.
        assert.throwsWithCode(() => cst.getNextChanges(optedIn, 2), kFailingUserStageError);
    });

    it("returns the endOfTransaction event of a transaction on two shards after the gap", function () {
        // A collection with a chunk on each shard, so that both shards take part in the transaction.
        const shared = dbA.getCollection("shared");
        assert.commandWorked(
            mongos.adminCommand({shardCollection: shared.getFullName(), key: {_id: 1}}),
        );
        assert.commandWorked(
            mongos.adminCommand({split: shared.getFullName(), middle: {_id: 100}}),
        );
        assert.commandWorked(
            mongos.adminCommand({
                moveChunk: shared.getFullName(),
                find: {_id: 150},
                to: st.shard1.shardName,
            }),
        );
        const openOnShared = (pipeline, options) =>
            cst.startWatchingChanges({
                pipeline: [{$changeStream: {...kOptions, ...options}}, ...pipeline],
                collection: shared,
                aggregateOptions: {cursor: {batchSize: 0}},
            });

        const reference = openOnShared([], {});
        runWithParamsAllNonConfigNodes(mongos.getDB("admin"), {allowEndOfTransaction: true}, () => {
            withSession(mongos, (session) => {
                withTxnAndAutoRetryOnMongos(
                    session,
                    () => {
                        const sessionColl = session
                            .getDatabase(dbA.getName())
                            .getCollection("shared");
                        assert.commandWorked(sessionColl.insertOne({_id: 1}));
                        assert.commandWorked(sessionColl.insertOne({_id: 150}));
                    },
                    {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}},
                );
            });
        });
        const [firstInsert, secondInsert, end] = cst.getNextChanges(reference, 3);
        assert.eq(
            [firstInsert, secondInsert, end].map((e) => e.operationType),
            ["insert", "insert", "endOfTransaction"],
        );

        // Resume from the first insert, with every insert hidden: the first surviving event is the
        // endOfTransaction event.
        const cursor = openOnShared([{$match: {operationType: {$ne: "insert"}}}], {
            showErrorsAsEvents: true,
            resumeAfter: firstInsert._id,
        });
        const results = cst.getNextChanges(cursor, 2);
        assert.eq(
            results.map((e) => e.operationType),
            ["error", "endOfTransaction"],
            results,
        );
        assert.eq(results[1]._id, end._id, results[1]);
    });
});
