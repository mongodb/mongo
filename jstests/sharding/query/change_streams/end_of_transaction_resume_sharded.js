/**
 * Correctness test for resuming a sharded change stream around a synthesized endOfTransaction event.
 *
 * Verifies:
 *  - Resuming from the endOfTransaction resume token yields NONE of the transaction's own events
 *    (the EOT shares its source commitTransaction timestamp but has a higher txnOpIndex, so the
 *    earlier operations of that transaction are correctly skipped).
 *  - Resuming from a mid-transaction operation's token yields the remaining operations of the
 *    transaction and exactly one endOfTransaction (no duplicates, nothing missing).
 *  - Resuming from one transaction's EOT token leaves another transaction that is still in flight
 *    unaffected: its operations and EOT are delivered once it commits.
 *
 * The stream is opened at collection scope so that the whole-db and whole-cluster passthrough suites
 * exercise the same resume behavior at those scopes.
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

import {withTxnAndAutoRetryOnMongos} from "jstests/libs/auto_retry_transaction_in_sharding.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {ServerStatusMetrics} from "jstests/libs/query/change_stream_metrics_util.js";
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

describe("endOfTransaction sharded resume", function () {
    const collName = "coll";

    before(function () {
        // 'allowEndOfTransaction' only exists in the current binaries. The multiversion suites run
        // some shards (and the mongos) on older binaries that reject the parameter at startup, so
        // only pass it when the end-of-transaction feature is available; otherwise the test cases
        // below are skipped anyway.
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
        this.db = this.st.s.getDB(jsTestName());
        assert.commandWorked(this.db.createCollection(collName));
        this.st.shardColl(this.db[collName], {_id: 1}, {_id: 10}, {_id: 10});
        this.txnOptions = {readConcern: {level: "snapshot"}, writeConcern: {w: "majority"}};
        this.sentinelId = 0;
    });

    after(function () {
        this.st.stop();
    });

    // Opens a collection-scoped change stream that requests endOfTransaction events, optionally
    // resuming after the given token.
    function openStream(cst, resumeAfter) {
        return cst.getChangeStream({
            watchMode: ChangeStreamWatchMode.kCollection,
            coll: collName,
            resumeAfter,
            options: {showExpandedEvents: true, showEndOfTransaction: "required"},
        });
    }

    itWhenEndOfTransactionIsUsable(
        () => this.db,
        "resumes correctly around a synthesized endOfTransaction",
        function () {
            withChangeStreamTest(this.db, (cst) => {
                const lsidMatches = (event, lsid) =>
                    event.hasOwnProperty("lsid") && bsonWoCompare(event.lsid.id, lsid.id) === 0;

                const initialStream = openStream(cst);

                // Multi-shard transaction with two inserts (one per shard).
                const lsid = withSession(this.st.s, (session) => {
                    withTxnAndAutoRetryOnMongos(
                        session,
                        () => {
                            const sessionColl = session.getDatabase(this.db.getName())[collName];
                            assert.commandWorked(sessionColl.insert({_id: 1, a: 0}));
                            assert.commandWorked(sessionColl.insert({_id: 11, a: 0}));
                        },
                        this.txnOptions,
                    );
                    return session.getSessionId();
                });

                const sid = "sentinel-" + ++this.sentinelId;
                assert.commandWorked(this.db[collName].insert({_id: sid}));

                const events = collectUntilSentinel(cst, initialStream, collName, sid);

                // Identify the transaction's events in order: its inserts, then exactly one EOT last.
                const txnEvents = events.filter((e) => lsidMatches(e, lsid));
                const eotCount = txnEvents.filter(
                    (e) => e.operationType === "endOfTransaction",
                ).length;
                assert.eq(eotCount, 1, {msg: "expected exactly one EOT in initial read", events});
                assert.eq(txnEvents[txnEvents.length - 1].operationType, "endOfTransaction", {
                    events,
                });
                const insertEvents = txnEvents.filter((e) => e.operationType === "insert");
                assert.eq(insertEvents.length, 2, {events});
                const eotEvent = txnEvents[txnEvents.length - 1];

                // (1) Resume from the EOT token: must see NONE of the transaction's own events and
                // must not trigger a lookback rebuild from the transaction's commit floor.
                {
                    const sid2 = "sentinel-" + ++this.sentinelId;
                    const metricDelta = ServerStatusMetrics.withServerStatusMetrics(
                        this.st.s.getDB(this.db.getName()),
                        () => {
                            const resumeStream = openStream(cst, eotEvent._id);
                            assert.commandWorked(this.db[collName].insert({_id: sid2}));
                            const resumed = collectUntilSentinel(cst, resumeStream, collName, sid2);
                            const resumedTxnEvents = resumed.filter((e) => lsidMatches(e, lsid));
                            assert.eq(resumedTxnEvents.length, 0, {
                                msg: "resuming from EOT token replayed transaction events",
                                resumed,
                            });
                        },
                    );
                    const eotMetrics =
                        ServerStatusMetrics.extractEndOfTransactionDelta(metricDelta);
                    assert.eq(eotMetrics.rebuildsSucceeded, 0, {
                        msg: "resuming from an EOT token triggered an unnecessary lookback rebuild",
                        eotMetrics,
                    });
                }

                // (2) Resume from the first transaction insert's token: must see the remaining insert(s)
                // and exactly one EOT, in order, with nothing duplicated or missing.
                {
                    const sid3 = "sentinel-" + ++this.sentinelId;
                    const resumeStream = openStream(cst, insertEvents[0]._id);
                    assert.commandWorked(this.db[collName].insert({_id: sid3}));
                    const resumed = collectUntilSentinel(cst, resumeStream, collName, sid3);
                    const resumedTxnEvents = resumed.filter((e) => lsidMatches(e, lsid));
                    const resumedInserts = resumedTxnEvents.filter(
                        (e) => e.operationType === "insert",
                    ).length;
                    const resumedEots = resumedTxnEvents.filter(
                        (e) => e.operationType === "endOfTransaction",
                    ).length;
                    assert.eq(resumedInserts, insertEvents.length - 1, {
                        msg: "wrong resumed inserts",
                        resumed,
                    });
                    assert.eq(resumedEots, 1, {
                        msg: "expected exactly one EOT after resume",
                        resumed,
                    });
                    assert.eq(
                        resumedTxnEvents[resumedTxnEvents.length - 1].operationType,
                        "endOfTransaction",
                        {msg: "EOT not last after resume", resumed},
                    );
                }
            });
        },
    );

    itWhenEndOfTransactionIsUsable(
        () => this.db,
        "resuming from one transaction's EOT preserves another in-flight transaction",
        function () {
            withChangeStreamTest(this.db, (cst) => {
                const lsidMatches = (event, lsid) =>
                    event.hasOwnProperty("lsid") && bsonWoCompare(event.lsid.id, lsid.id) === 0;

                const initialStream = openStream(cst);

                const lsidA = withSession(this.st.s, (session) => {
                    withTxnAndAutoRetryOnMongos(
                        session,
                        () => {
                            const sessionColl = session.getDatabase(this.db.getName())[collName];
                            assert.commandWorked(sessionColl.insert({_id: 2, a: 0}));
                            assert.commandWorked(sessionColl.insert({_id: 12, a: 0}));
                        },
                        this.txnOptions,
                    );
                    return session.getSessionId();
                });

                const sidA = "sentinel-" + ++this.sentinelId;
                assert.commandWorked(this.db[collName].insert({_id: sidA}));
                const initialEvents = collectUntilSentinel(cst, initialStream, collName, sidA);
                const eotA = initialEvents.find(
                    (event) =>
                        lsidMatches(event, lsidA) && event.operationType === "endOfTransaction",
                );
                assert(eotA, "expected an EOT for the first transaction", {initialEvents});

                let resumeStream;
                let lsidB;
                let resumed;
                const metricDelta = ServerStatusMetrics.withServerStatusMetrics(
                    this.st.s.getDB(this.db.getName()),
                    () => {
                        withSession(this.st.s, (session) => {
                            withTxnAndAutoRetryOnMongos(
                                session,
                                () => {
                                    if (resumeStream) {
                                        resumeStream.cursor.close();
                                    }
                                    const sessionColl = session.getDatabase(this.db.getName())[
                                        collName
                                    ];
                                    assert.commandWorked(sessionColl.insert({_id: 3, a: 1}));
                                    assert.commandWorked(sessionColl.insert({_id: 13, a: 1}));
                                    // Open the resumed stream while this transaction is still in
                                    // flight: it has no EOT token yet.
                                    resumeStream = openStream(cst, eotA._id);
                                },
                                this.txnOptions,
                            );
                            lsidB = session.getSessionId();
                        });

                        const sidB = "sentinel-" + ++this.sentinelId;
                        assert.commandWorked(this.db[collName].insert({_id: sidB}));
                        resumed = collectUntilSentinel(cst, resumeStream, collName, sidB);
                    },
                );

                const replayedA = resumed.filter((event) => lsidMatches(event, lsidA));
                assert.eq(replayedA.length, 0, {
                    msg: "resuming from an EOT token replayed the other transaction's events",
                    resumed,
                });

                const eventsB = resumed.filter((event) => lsidMatches(event, lsidB));
                const insertsB = eventsB.filter((event) => event.operationType === "insert");
                const eotsB = eventsB.filter((event) => event.operationType === "endOfTransaction");
                assert.eq(insertsB.length, 2, {msg: "wrong inserts for in-flight txn", resumed});
                assert.eq(eotsB.length, 1, {
                    msg: "expected exactly one EOT for the in-flight txn",
                    resumed,
                });
                assert.eq(eventsB[eventsB.length - 1].operationType, "endOfTransaction", {
                    msg: "EOT for the in-flight txn not last",
                    resumed,
                });

                const eotMetrics = ServerStatusMetrics.extractEndOfTransactionDelta(metricDelta);
                assert.eq(eotMetrics.rebuildsSucceeded, 0, {
                    msg: "unexpected lookback rebuild after resuming from an EOT token",
                    eotMetrics,
                });
            });
        },
    );
});
