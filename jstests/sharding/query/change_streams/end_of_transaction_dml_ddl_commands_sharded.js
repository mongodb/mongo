/**
 * Tests that every DML command that can modify data inside a transaction (insert, update, replace,
 * delete, findAndModify and bulkWrite) produces change events carrying the transaction's lsid and
 * txnNumber, followed by exactly one endOfTransaction event, when the transaction runs on a sharded
 * cluster, both when it writes on a single shard and when it writes on two shards and commits
 * through two-phase commit. Also checks the events of a 'create' inside a sharded transaction that
 * stays on one shard, and that a transaction that creates a collection and also writes on another
 * shard cannot commit, because a shard that created a collection cannot prepare the transaction,
 * and produces no events.
 *
 * The sharded collection has one chunk on each shard: documents with '_id' below 100 live on
 * shard0 and the others on shard1. Events of a cross-shard transaction come from different shards
 * and arrive in no fixed order, so they are compared without regard to order.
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
import {after, before, describe} from "jstests/libs/mochalite.js";
import {
    ChangeStreamTest,
    isEndOfTransactionUsable,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
} from "jstests/libs/query/change_stream_util.js";
import {
    assertTxnEvents,
    openEndOfTransactionStreams,
    runAbortedTxnAndAssertNoEvents,
    runTxnAndDrain,
} from "jstests/libs/query/change_stream_end_of_transaction_util.js";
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

describe("change events of DML and DDL commands inside a sharded transaction", function () {
    const dbName = jsTestName() + "_db";
    const collName = "coll";
    const otherCollName = "other";
    const kMiddle = 100;

    let st;
    let mongos;
    let testDb;
    let coll;
    let session;
    let sessionDb;
    let sessionColl;
    let cst;
    let streams;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            rs: {
                nodes: 1,
                setParameter: {
                    writePeriodicNoops: true,
                    periodicNoopIntervalSecs: 1,
                    // Required for the shards to record the end-of-transaction accounting metadata
                    // from which endOfTransaction events are synthesized.
                    allowEndOfTransaction: true,
                },
            },
            other: {
                configOptions: {
                    setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
                },
            },
        });
        st.stopBalancer();
        mongos = st.s;
        testDb = mongos.getDB(dbName);
        coll = testDb[collName];

        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
        );
        // Both collections are sharded with one chunk per shard, so that transactions can write
        // on both shards. Sharding cannot be done inside a transaction.
        for (const name of [collName, otherCollName]) {
            const ns = `${dbName}.${name}`;
            assert.commandWorked(mongos.adminCommand({shardCollection: ns, key: {_id: 1}}));
            assert.commandWorked(mongos.adminCommand({split: ns, middle: {_id: kMiddle}}));
            assert.commandWorked(
                mongos.adminCommand({moveChunk: ns, find: {_id: kMiddle}, to: st.shard1.shardName}),
            );
        }

        session = mongos.startSession({causalConsistency: false});
        sessionDb = session.getDatabase(dbName);
        sessionColl = sessionDb[collName];

        // The 'showEndOfTransaction' option is unavailable in multiversion suites and with v1
        // change stream readers. The cases below are skipped there, so do not open the streams.
        if (isEndOfTransactionUsable(testDb)) {
            cst = new ChangeStreamTest(testDb);
            // A 'required' stream needs the parameter enabled when it is opened.
            streams = runWithParamsAllNonConfigNodes(testDb, {allowEndOfTransaction: true}, () =>
                openEndOfTransactionStreams(cst, testDb, collName),
            );
        }
    });

    after(function () {
        cst?.cleanUp();
        session.endSession();
        st.stop();
    });

    // A document key on shard0 and the matching one on shard1.
    const lo = (n) => n;
    const hi = (n) => kMiddle + n;

    const op = (operationType, id, name = collName) => ({operationType, coll: name, id});

    // Defines a case that is skipped unless endOfTransaction events are usable. The streams must
    // see the parameter enabled for their whole lifetime, independently of the default value.
    const itUsable = (name, block) =>
        itWhenEndOfTransactionIsUsable(
            () => testDb,
            name,
            function () {
                runWithParamsAllNonConfigNodes(testDb, {allowEndOfTransaction: true}, () =>
                    block.call(this),
                );
            },
        );

    /**
     * Runs 'txnFn' in a transaction and asserts that it produced 'expectedOps' followed by one
     * endOfTransaction event. The whole-database stream sees all of 'expectedOps'; the collection
     * stream only those on the watched collection.
     */
    function runTxnAndAssertEvents(
        label,
        {setup, txnFn, expectedOps, txnOptions, ordered = false, dbStreamOnly = false},
    ) {
        const result = runTxnAndDrain({
            cst,
            db: testDb,
            collName,
            streams,
            session,
            label,
            setup,
            txnFn,
            txnOptions,
        });
        const opts = {ordered};
        assertTxnEvents(result.dbEvents, result, expectedOps, dbName, opts);
        if (dbStreamOnly) {
            // The collection stream does not watch the collection the transaction used.
            assert.eq(0, result.collEvents.length, "unexpected events on the collection stream", {
                collEvents: result.collEvents,
            });
            return;
        }
        assertTxnEvents(
            result.collEvents,
            result,
            expectedOps.filter((o) => o.coll === collName),
            dbName,
            opts,
        );
    }

    itUsable("closes the transaction of an insert on one shard", function () {
        runTxnAndAssertEvents("insertOneShard", {
            txnFn: () => assert.commandWorked(sessionColl.insert({_id: lo(1)})),
            expectedOps: [op("insert", lo(1))],
        });
    });

    itUsable("closes the transaction of an insert on two shards", function () {
        runTxnAndAssertEvents("insertTwoShards", {
            txnFn: () => assert.commandWorked(sessionColl.insertMany([{_id: lo(2)}, {_id: hi(2)}])),
            expectedOps: [op("insert", lo(2)), op("insert", hi(2))],
        });
    });

    itUsable("closes the transaction of an update on two shards", function () {
        runTxnAndAssertEvents("updateTwoShards", {
            setup: () =>
                assert.commandWorked(
                    coll.insertMany([
                        {_id: lo(3), a: 0},
                        {_id: hi(3), a: 0},
                    ]),
                ),
            txnFn: () => {
                assert.commandWorked(sessionColl.updateOne({_id: lo(3)}, {$set: {a: 1}}));
                assert.commandWorked(sessionColl.updateOne({_id: hi(3)}, {$set: {a: 1}}));
            },
            expectedOps: [op("update", lo(3)), op("update", hi(3))],
        });
    });

    itUsable("closes the transaction of an updateMany that spans two shards", function () {
        runTxnAndAssertEvents("updateManyTwoShards", {
            setup: () =>
                assert.commandWorked(
                    coll.insertMany([
                        {_id: lo(4), g: 4},
                        {_id: hi(4), g: 4},
                    ]),
                ),
            txnFn: () => assert.commandWorked(sessionColl.updateMany({g: 4}, {$set: {a: 1}})),
            expectedOps: [op("update", lo(4)), op("update", hi(4))],
        });
    });

    itUsable("closes the transaction of a replace on two shards", function () {
        runTxnAndAssertEvents("replaceTwoShards", {
            setup: () =>
                assert.commandWorked(
                    coll.insertMany([
                        {_id: lo(5), a: 0},
                        {_id: hi(5), a: 0},
                    ]),
                ),
            txnFn: () => {
                assert.commandWorked(sessionColl.replaceOne({_id: lo(5)}, {_id: lo(5), b: 1}));
                assert.commandWorked(sessionColl.replaceOne({_id: hi(5)}, {_id: hi(5), b: 1}));
            },
            expectedOps: [op("replace", lo(5)), op("replace", hi(5))],
        });
    });

    itUsable("closes the transaction of a delete on two shards", function () {
        runTxnAndAssertEvents("deleteTwoShards", {
            setup: () =>
                assert.commandWorked(
                    coll.insertMany([
                        {_id: lo(6), g: 6},
                        {_id: hi(6), g: 6},
                    ]),
                ),
            txnFn: () => assert.commandWorked(sessionColl.deleteMany({g: 6})),
            expectedOps: [op("delete", lo(6)), op("delete", hi(6))],
        });
    });

    itUsable("closes the transaction of findAndModify commands on two shards", function () {
        const fam = (query, rest) =>
            assert.commandWorked(sessionDb.runCommand({findAndModify: collName, query, ...rest}));
        runTxnAndAssertEvents("findAndModifyTwoShards", {
            setup: () =>
                assert.commandWorked(
                    coll.insertMany([
                        {_id: lo(7), a: 0},
                        {_id: hi(7), a: 0},
                        {_id: lo(8), a: 0},
                        {_id: hi(8), a: 0},
                    ]),
                ),
            txnFn: () => {
                fam({_id: lo(7)}, {update: {$set: {a: 1}}});
                fam({_id: hi(7)}, {update: {_id: hi(7), b: 1}});
                fam({_id: lo(8)}, {remove: true});
                fam({_id: hi(8)}, {remove: true});
                fam({_id: lo(9)}, {update: {$set: {a: 1}}, upsert: true});
                fam({_id: hi(9)}, {update: {$set: {a: 1}}, upsert: true});
            },
            expectedOps: [
                op("update", lo(7)),
                op("replace", hi(7)),
                op("delete", lo(8)),
                op("delete", hi(8)),
                op("insert", lo(9)),
                op("insert", hi(9)),
            ],
        });
    });

    itUsable(
        "closes the transaction of upserts that update existing documents on two shards",
        function () {
            runTxnAndAssertEvents("upsertExistingTwoShards", {
                setup: () =>
                    assert.commandWorked(
                        coll.insertMany([
                            {_id: lo(15), a: 0},
                            {_id: hi(15), a: 0},
                        ]),
                    ),
                txnFn: () => {
                    const upsert = (_id) =>
                        assert.commandWorked(
                            sessionColl.updateOne({_id}, {$set: {a: 1}}, {upsert: true}),
                        );
                    upsert(lo(15));
                    upsert(hi(15));
                },
                expectedOps: [op("update", lo(15)), op("update", hi(15))],
            });
        },
    );

    itUsable(
        "closes the transaction of findAndModify upserts that update existing documents on two shards",
        function () {
            const upsert = (_id) =>
                assert.commandWorked(
                    sessionDb.runCommand({
                        findAndModify: collName,
                        query: {_id},
                        update: {$set: {a: 1}},
                        upsert: true,
                    }),
                );
            runTxnAndAssertEvents("findAndModifyUpsertExistingTwoShards", {
                setup: () =>
                    assert.commandWorked(
                        coll.insertMany([
                            {_id: lo(16), a: 0},
                            {_id: hi(16), a: 0},
                        ]),
                    ),
                txnFn: () => {
                    upsert(lo(16));
                    upsert(hi(16));
                },
                expectedOps: [op("update", lo(16)), op("update", hi(16))],
            });
        },
    );

    itUsable(
        "closes the transaction of a bulkWrite across two shards and two collections",
        function () {
            const ns = (name) => ({ns: `${dbName}.${name}`});
            runTxnAndAssertEvents("bulkWriteTwoShards", {
                setup: () => {
                    assert.commandWorked(
                        coll.insertMany([{_id: lo(10), a: 0}, {_id: hi(10), a: 0}, {_id: lo(11)}]),
                    );
                    assert.commandWorked(testDb[otherCollName].insert({_id: hi(12)}));
                },
                txnFn: () => {
                    const res = assert.commandWorked(
                        session.getDatabase("admin").runCommand({
                            bulkWrite: 1,
                            ops: [
                                {insert: 0, document: {_id: lo(13)}},
                                {insert: 0, document: {_id: hi(13)}},
                                {update: 0, filter: {_id: lo(10)}, updateMods: {$set: {a: 1}}},
                                {update: 0, filter: {_id: hi(10)}, updateMods: {_id: hi(10), b: 1}},
                                {delete: 0, filter: {_id: lo(11)}},
                                {insert: 1, document: {_id: lo(14)}},
                                {delete: 1, filter: {_id: hi(12)}},
                            ],
                            nsInfo: [ns(collName), ns(otherCollName)],
                        }),
                    );
                    assert.eq(0, res.nErrors, "bulkWrite reported errors", {res});
                },
                expectedOps: [
                    op("insert", lo(13)),
                    op("insert", hi(13)),
                    op("update", lo(10)),
                    op("replace", hi(10)),
                    op("delete", lo(11)),
                    op("insert", lo(14), otherCollName),
                    op("delete", hi(12), otherCollName),
                ],
            });
        },
    );

    itUsable("closes the transaction of a create through mongos", function () {
        // mongos accepts creating new, unsharded collections, which live on
        // the primary shard. Pin down the events it produces.
        const newCollName = jsTestName() + "_created";
        runTxnAndAssertEvents("createThroughMongos", {
            txnFn: () => {
                assert.commandWorked(sessionDb.createCollection(newCollName));
                assert.commandWorked(sessionDb[newCollName].insert({_id: 1}));
            },
            expectedOps: [
                {operationType: "create", coll: newCollName},
                {operationType: "insert", coll: newCollName},
            ],
            // 'create' does not support snapshot read concern in a transaction.
            txnOptions: {readConcern: {level: "local"}, writeConcern: {w: "majority"}},
            ordered: true,
            dbStreamOnly: true,
        });
    });

    // A shard that created a collection in a transaction cannot prepare it, so a transaction that
    // creates a collection and also writes on another shard fails at commit.
    for (const [name, createFirst] of [
        ["a create followed by a write on another shard", true],
        ["a write on another shard followed by a create", false],
    ]) {
        itUsable(`aborts a transaction with ${name} and produces no events`, function () {
            const newCollName = `${jsTestName()}_created_${createFirst ? "first" : "last"}`;
            runAbortedTxnAndAssertNoEvents({
                cst,
                db: testDb,
                collName,
                streams,
                session,
                label: `crossShardCreate_${createFirst}`,
                txnFn: () => {
                    // The new collection is unsharded and lives on the primary shard, shard0.
                    // Documents with '_id' of at least 'kMiddle' live on shard1.
                    const create = () =>
                        assert.commandWorked(sessionDb.createCollection(newCollName));
                    const write = () => assert.commandWorked(sessionColl.insert({_id: hi(90)}));
                    if (createFirst) {
                        create();
                        write();
                    } else {
                        write();
                        create();
                    }
                    assert.commandFailedWithCode(
                        session.commitTransaction_forTesting(),
                        ErrorCodes.OperationNotSupportedInTransaction,
                    );
                },
            });
        });
    }
});
