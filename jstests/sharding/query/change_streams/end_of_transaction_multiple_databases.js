/**
 * Replays a transactional workload that spans multiple collections, multiple databases and multiple
 * shards through collection-, database- and cluster-level change streams.
 *
 * Each database is pinned to a different shard, so a transaction that writes to both databases is a
 * coordinated (multi-shard) transaction whose endOfTransaction events are synthesized by the router
 * from the commit-time accounting metadata. The workload also contains single-shard transactions,
 * whose endOfTransaction events are synthesized by the shard's unwind stage.
 *
 * The test verifies that every involved collection stream and every involved database stream sees
 * exactly the transactional events of its own scope and that each committed transaction is closed
 * by a final endOfTransaction event, and that a single whole-cluster stream sees all of them.
 *
 * It additionally verifies that change streams opened on an unrelated collection and on an unrelated
 * database observe no transactional events and no endOfTransaction events.
 *
 * The streams are opened with 'doNotModifyInPassthroughs' so that the watched scope stays exact even
 * in the whole-db / whole-cluster passthrough suites, which would otherwise upconvert the streams
 * and let every endOfTransaction event through.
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
import {after, before, describe} from "jstests/libs/mochalite.js";
import {
    ChangeStreamWatchMode,
    collectUntilSentinel,
    isShowEndOfTransactionChangeStreamOptionAvailable,
    itWhenEndOfTransactionIsUsable,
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

const kTxnOptions = {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}};
const kMajority = {writeConcern: {w: "majority"}};

// Returns a stable key identifying the transaction an event belongs to. Only the lsid's 'id' is
// used: change events carry a 'uid' that the session's lsid does not.
function txnKey(lsid, txnNumber) {
    return tojsononeline({lsidId: lsid.id, txnNumber});
}

// Asserts that 'events' contains exactly the transactions expected for the watched scope, that each
// transaction wrote exactly the expected documents, and that each committed transaction is closed by
// exactly one trailing endOfTransaction event. 'expected' maps a transaction key to
// {lsid, txnNumber, ids}.
function assertScopeEvents(events, expected) {
    const observedIds = new Map();
    const finished = new Set();
    for (const event of events) {
        if (!event.hasOwnProperty("lsid") || !event.hasOwnProperty("txnNumber")) {
            continue;
        }
        const key = txnKey(event.lsid, event.txnNumber);
        assert(expected.has(key), "observed a transaction that does not belong to this scope", {
            event,
            expectedKeys: Array.from(expected.keys()),
        });
        if (event.operationType === "endOfTransaction") {
            assert(!finished.has(key), "duplicate endOfTransaction for transaction", {
                event,
                events,
            });
            finished.add(key);
        } else {
            assert(!finished.has(key), "observed a transaction event after its endOfTransaction", {
                event,
                events,
            });
            if (!observedIds.has(key)) {
                observedIds.set(key, []);
            }
            observedIds.get(key).push(event.documentKey._id);
        }
    }

    for (const [key, {ids}] of expected) {
        assert(finished.has(key), "transaction was not closed by an endOfTransaction", {
            key,
            events,
        });
        assert.sameMembers(
            ids,
            observedIds.get(key) || [],
            "unexpected transactional events for the scope",
            undefined,
            {key, events},
        );
    }
}

// Builds the expected per-scope transaction map from the workload results, keeping only the writes
// that fall into the watched scope.
function expectedForScope(txnResults, matches) {
    const expected = new Map();
    for (const {lsid, txnNumber, writes} of txnResults) {
        const ids = writes.filter(matches).map((w) => w.id);
        if (ids.length > 0) {
            expected.set(txnKey(lsid, txnNumber), {lsid, txnNumber, ids});
        }
    }
    return expected;
}

describe("endOfTransaction across multiple collections, databases and shards", function () {
    const collA1 = "collA1";
    const collA2 = "collA2";
    const collB1 = "collB1";
    const collB2 = "collB2";
    const unrelatedColl = "unrelatedColl";
    const sentinelA = "sentinelA";
    const sentinelB = "sentinelB";
    const sentinelU = "sentinelU";
    const clusterSentinel = "clusterSentinel";

    let st;
    let mongos;
    let dbA;
    let dbB;
    let dbU;
    let dbAName;
    let dbBName;
    let dbUName;

    before(function () {
        // 'allowEndOfTransaction' only exists in the current binaries. The multiversion suites run
        // some shards (and the mongos) on older binaries that reject the parameter at startup, so
        // only pass it when the end-of-transaction feature is available; otherwise the test cases
        // below are skipped anyway.
        const eotParams = isShowEndOfTransactionChangeStreamOptionAvailable()
            ? {allowEndOfTransaction: true}
            : {};
        // Periodic noops advance each shard's high water mark, which a whole-cluster change stream
        // needs before it will return events.
        st = new ShardingTest({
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
        st.stopBalancer();
        mongos = st.s;

        dbAName = jsTestName() + "_a";
        dbBName = jsTestName() + "_b";
        dbUName = jsTestName() + "_u";

        // Pin dbA and dbB to different shards so a transaction that writes to both is coordinated.
        // dbU is pinned to shard0 but is never written by the workload.
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbAName, primaryShard: st.shard0.shardName}),
        );
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbBName, primaryShard: st.shard1.shardName}),
        );
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbUName, primaryShard: st.shard0.shardName}),
        );

        dbA = mongos.getDB(dbAName);
        dbB = mongos.getDB(dbBName);
        dbU = mongos.getDB(dbUName);

        // Create every collection up front so the change streams can be opened before the workload
        // runs and so the collections contain exactly the writes performed below.
        for (const collName of [collA1, collA2, unrelatedColl, sentinelA]) {
            assert.commandWorked(dbA.createCollection(collName));
        }
        for (const collName of [collB1, collB2, sentinelB]) {
            assert.commandWorked(dbB.createCollection(collName));
        }
        for (const collName of [sentinelU, clusterSentinel]) {
            assert.commandWorked(dbU.createCollection(collName));
        }
    });

    after(function () {
        st.stop();
    });

    // Opens a change stream for the given scope, exempt from the whole-db / whole-cluster
    // passthrough upconversion so that the watched scope stays exact.
    function openStream(cst, watchMode, collName) {
        const stage = {showExpandedEvents: true, showEndOfTransaction: "required"};
        if (watchMode === ChangeStreamWatchMode.kCluster) {
            stage.allChangesForCluster = true;
        }
        return cst.startWatchingChanges({
            pipeline: [{$changeStream: stage}],
            collection: watchMode === ChangeStreamWatchMode.kCollection ? collName : 1,
            doNotModifyInPassthroughs: true,
        });
    }

    // Runs the transactional workload: two single-shard transactions and two coordinated
    // (multi-shard) transactions that together touch multiple collections and databases. 'tag'
    // makes the written ids unique per test case, so every case can run independently. Returns, for
    // every transaction, its identity and the documents it wrote.
    function runWorkload(tag) {
        const id = (name) => `${tag}-${name}`;
        const workload = [
            // Single-shard transaction on shard0.
            [{db: dbA, coll: collA1, id: id("t1-a1")}],
            // Single-shard transaction on shard1.
            [{db: dbB, coll: collB1, id: id("t2-b1")}],
            // Coordinated transaction spanning both shards and all four transactional collections.
            [
                {db: dbA, coll: collA1, id: id("t3-a1")},
                {db: dbA, coll: collA2, id: id("t3-a2")},
                {db: dbB, coll: collB1, id: id("t3-b1")},
                {db: dbB, coll: collB2, id: id("t3-b2")},
            ],
            // Coordinated transaction spanning both shards and two collections.
            [
                {db: dbA, coll: collA2, id: id("t4-a2")},
                {db: dbB, coll: collB2, id: id("t4-b2")},
            ],
        ];

        const results = [];
        withSession(mongos, (session) => {
            for (const writes of workload) {
                withTxnAndAutoRetryOnMongos(
                    session,
                    () => {
                        for (const {db, coll, id: docId} of writes) {
                            assert.commandWorked(
                                session
                                    .getDatabase(db.getName())
                                    .getCollection(coll)
                                    .insertOne({_id: docId}),
                            );
                        }
                    },
                    kTxnOptions,
                );
                results.push({
                    lsid: session.getSessionId(),
                    txnNumber: session.getTxnNumber_forTesting(),
                    writes: writes.map((w) => ({
                        dbName: w.db.getName(),
                        collName: w.coll,
                        id: w.id,
                    })),
                });
            }
        });
        return results;
    }

    function insertSentinel(coll, id) {
        assert.commandWorked(coll.insertOne({_id: id}, kMajority));
    }

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbAName),
        "replays each collection's transactional events and closes every transaction",
        function () {
            withChangeStreamTest(dbA, (cstA) => {
                withChangeStreamTest(dbB, (cstB) => {
                    const a1Stream = openStream(cstA, ChangeStreamWatchMode.kCollection, collA1);
                    const a2Stream = openStream(cstA, ChangeStreamWatchMode.kCollection, collA2);
                    const b1Stream = openStream(cstB, ChangeStreamWatchMode.kCollection, collB1);
                    const b2Stream = openStream(cstB, ChangeStreamWatchMode.kCollection, collB2);

                    const txns = runWorkload("coll");

                    // Bound every collection stream with a sentinel inserted into the same collection.
                    insertSentinel(dbA[collA1], "sentinel-a1");
                    insertSentinel(dbA[collA2], "sentinel-a2");
                    insertSentinel(dbB[collB1], "sentinel-b1");
                    insertSentinel(dbB[collB2], "sentinel-b2");

                    assertScopeEvents(
                        collectUntilSentinel(cstA, a1Stream, collA1, "sentinel-a1"),
                        expectedForScope(
                            txns,
                            (w) => w.dbName === dbAName && w.collName === collA1,
                        ),
                    );
                    assertScopeEvents(
                        collectUntilSentinel(cstA, a2Stream, collA2, "sentinel-a2"),
                        expectedForScope(
                            txns,
                            (w) => w.dbName === dbAName && w.collName === collA2,
                        ),
                    );
                    assertScopeEvents(
                        collectUntilSentinel(cstB, b1Stream, collB1, "sentinel-b1"),
                        expectedForScope(
                            txns,
                            (w) => w.dbName === dbBName && w.collName === collB1,
                        ),
                    );
                    assertScopeEvents(
                        collectUntilSentinel(cstB, b2Stream, collB2, "sentinel-b2"),
                        expectedForScope(
                            txns,
                            (w) => w.dbName === dbBName && w.collName === collB2,
                        ),
                    );
                });
            });
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbAName),
        "replays each database's transactional events and closes every transaction",
        function () {
            withChangeStreamTest(dbA, (cstA) => {
                withChangeStreamTest(dbB, (cstB) => {
                    const aStream = openStream(cstA, ChangeStreamWatchMode.kDb);
                    const bStream = openStream(cstB, ChangeStreamWatchMode.kDb);

                    const txns = runWorkload("db");

                    // Bound each database stream with a sentinel in a dedicated collection of that database.
                    insertSentinel(dbA[sentinelA], "sentinel-db-a");
                    insertSentinel(dbB[sentinelB], "sentinel-db-b");

                    assertScopeEvents(
                        collectUntilSentinel(cstA, aStream, sentinelA, "sentinel-db-a"),
                        expectedForScope(txns, (w) => w.dbName === dbAName),
                    );
                    assertScopeEvents(
                        collectUntilSentinel(cstB, bStream, sentinelB, "sentinel-db-b"),
                        expectedForScope(txns, (w) => w.dbName === dbBName),
                    );
                });
            });
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbAName),
        "replays all transactional events on a single whole-cluster change stream",
        function () {
            withChangeStreamTest(mongos.getDB("admin"), (adminCst) => {
                const stream = openStream(adminCst, ChangeStreamWatchMode.kCluster);

                const txns = runWorkload("cluster");

                insertSentinel(dbU[clusterSentinel], "sentinel-cluster");

                assertScopeEvents(
                    collectUntilSentinel(adminCst, stream, clusterSentinel, "sentinel-cluster"),
                    expectedForScope(txns, () => true),
                );
            });
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbAName),
        "observes no transactional or endOfTransaction events on an unrelated collection",
        function () {
            withChangeStreamTest(dbA, (cstA) => {
                const stream = openStream(cstA, ChangeStreamWatchMode.kCollection, unrelatedColl);

                // The workload writes only to the transactional collections, never to 'unrelatedColl'.
                runWorkload("unrelColl");

                insertSentinel(dbA[unrelatedColl], "sentinel-unrelated");

                const events = collectUntilSentinel(
                    cstA,
                    stream,
                    unrelatedColl,
                    "sentinel-unrelated",
                );
                assert.eq(0, events.length, "unrelated collection observed change events", {
                    events,
                });
            });
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => mongos.getDB(dbAName),
        "observes no transactional or endOfTransaction events on an unrelated database",
        function () {
            withChangeStreamTest(dbU, (cstU) => {
                const stream = openStream(cstU, ChangeStreamWatchMode.kDb);

                // The workload writes only to dbA and dbB, never to dbU.
                runWorkload("unrelDb");

                insertSentinel(dbU[sentinelU], "sentinel-unrelated-db");

                const events = collectUntilSentinel(
                    cstU,
                    stream,
                    sentinelU,
                    "sentinel-unrelated-db",
                );
                assert.eq(0, events.length, "unrelated database observed change events", {events});
            });
        },
    );
});
