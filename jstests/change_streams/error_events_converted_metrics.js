/**
 * showErrorsAsEvents: every delivered error event bumps exactly one 'changeStreams.error.converted'
 * counter, once across the cluster, on the node that builds it. Error events that are swallowed at
 * the client's resume token (by the resume stage on a replica set, or by mongos on a sharded
 * cluster) are not counted. The counters are registered at startup on mongod and mongos:
 * registering one lazily, after the serverStatus metric tree is frozen, would abort the server.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   requires_fcv_91,
 *   multiversion_incompatible,
 *   assumes_read_preference_unchanged,
 *   change_stream_does_not_expect_txns,
 *   requires_replication,
 *   uses_change_streams,
 *   uses_transactions,
 * ]
 */
import {
    assertDropAndRecreateCollection,
    assertDropCollection,
} from "jstests/libs/collection_drop_recreate.js";
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {ServerStatusMetrics} from "jstests/libs/query/change_stream_metrics_util.js";
import {
    canonicalizeEventForTesting,
    ChangeStreamTest,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";

skipTestIfErrorsAsEventsDisabled(db);

const kCounters = [
    "userPipeline",
    "internalPipeline",
    "changeStreamHistoryLost",
    "changeStreamResumedTokenFilteredOut",
    "bsonObjectTooLarge",
];
const kNoneCounted = Object.fromEntries(kCounters.map((counter) => [counter, 0]));

// A $convert that fails on any event whose 'a' is not a number.
const kPoisonPipeline = [
    {$addFields: {converted: {$convert: {input: "$fullDocument.a", to: "int"}}}},
];

// Large enough that pre-image + post-image + updatedFields exceed the 16MB BSON limit.
const kLargeStringSize = 8 * 1024 * 1024;

// Drops the fields these tests do not assert: the unknowable top-level fields (resume token,
// cluster time, ...) and every error sub-field not explicitly expected.
function stripUnassertedErrorFields(event, expected) {
    event = canonicalizeEventForTesting(event, expected);
    const expectedError = expected?.error ?? {};
    if (event.error) {
        for (const field of Object.keys(event.error)) {
            if (!(field in expectedError)) {
                delete event.error[field];
            }
        }
    }
    return event;
}

// Reads the changeStreams.error.converted counters out of a serverStatus metrics diff, treating a
// missing leaf as 0.
function readConverted(delta) {
    const converted = delta.changeStreams?.error?.converted ?? {};
    return Object.fromEntries(kCounters.map((counter) => [counter, converted[counter] ?? 0]));
}

// Every mongos in the cluster: a suite may run several, and each command may reach any of them.
// Reuses the shell's own router connections rather than dialing the hosts in 'config.mongos',
// which some fixtures advertise under an address the routers do not listen on.
function getEveryRouter(testDB) {
    if (!FixtureHelpers.isMongos(testDB)) {
        return [];
    }
    const conn = testDB.getMongo();
    return conn.isMultiRouter ? conn._mongoConnections : [conn];
}

// Sums the converted counters over every mongos in 'routers'.
function readConvertedOnRouters(routers) {
    const total = {...kNoneCounted};
    for (const router of routers) {
        const counts = readConverted(ServerStatusMetrics.getSsMetrics(router.getDB("admin")));
        for (const counter of kCounters) {
            total[counter] += counts[counter];
        }
    }
    return total;
}

// Runs 'fn' and returns how much each converted counter moved across the cluster: every shard node
// (or replica set node), plus every mongos.
function convertedDeltaAcrossCluster(testDB, routers, fn) {
    const routersBefore = readConvertedOnRouters(routers);
    const shards = readConverted(
        ServerStatusMetrics.withServerStatusMetricsAcrossCluster(testDB, fn),
    );
    const routersAfter = readConvertedOnRouters(routers);
    return Object.fromEntries(
        kCounters.map((counter) => [
            counter,
            shards[counter] + routersAfter[counter] - routersBefore[counter],
        ]),
    );
}

describe("changeStreams.error.converted metrics", function () {
    let testDB;
    let routers;
    let coll;
    let cst;

    before(function () {
        testDB = db.getSiblingDB(jsTestName());
        routers = getEveryRouter(testDB);
        cst = new ChangeStreamTest(testDB, {eventModifier: stripUnassertedErrorFields});
    });

    beforeEach(function () {
        coll = assertDropAndRecreateCollection(testDB, "test", {
            changeStreamPreAndPostImages: {enabled: true},
        });
    });

    afterEach(function () {
        cst.cleanUp();
    });

    after(function () {
        assertDropCollection(testDB, "test");
    });

    it("registers every counter at startup, on every node", function () {
        const responses = FixtureHelpers.runCommandOnAllShards({
            db: testDB,
            cmdObj: {serverStatus: 1, metrics: 1},
            primaryNodeOnly: false,
        });
        for (const conn of [testDB.getMongo(), ...routers]) {
            responses.push(assert.commandWorked(conn.adminCommand({serverStatus: 1, metrics: 1})));
        }
        for (const response of responses) {
            const converted = response.metrics.changeStreams.error.converted;
            for (const counter of kCounters) {
                assert.neq(converted[counter], undefined, `missing counter ${counter}`, {
                    converted,
                });
            }
        }
    });

    it("counts a converted user-pipeline failure once", function () {
        const delta = convertedDeltaAcrossCluster(testDB, routers, () => {
            const cursor = cst.startWatchingChanges({
                pipeline: [{$changeStream: {showErrorsAsEvents: true}}, ...kPoisonPipeline],
                collection: coll.getName(),
            });
            assert.commandWorked(coll.insertOne({_id: "poison", a: "not-a-number"}));
            cst.assertNextChangesEqual({
                cursor,
                expectedChanges: [
                    {
                        operationType: "error",
                        ns: {db: testDB.getName(), coll: coll.getName()},
                        documentKey: {_id: "poison"},
                        error: {source: "user-pipeline"},
                    },
                ],
            });
        });
        assert.eq(delta, {...kNoneCounted, userPipeline: 1});
    });

    it("does not count an error event swallowed at the client's resume token", function () {
        const cursor = cst.startWatchingChanges({
            pipeline: [{$changeStream: {showErrorsAsEvents: true}}, ...kPoisonPipeline],
            collection: coll.getName(),
        });
        assert.commandWorked(coll.insertOne({_id: "poison", a: "not-a-number"}));
        // A raw read: the error event's resume token is needed to resume from below.
        const errorEvent = cst.getOneChange(cursor);
        assert.eq(errorEvent.operationType, "error", "expected an error event", {errorEvent});

        // Resuming from the error event re-runs the failing event, which is the client's token.
        const delta = convertedDeltaAcrossCluster(testDB, routers, () => {
            const resumed = cst.startWatchingChanges({
                pipeline: [
                    {$changeStream: {showErrorsAsEvents: true, resumeAfter: errorEvent._id}},
                    ...kPoisonPipeline,
                ],
                collection: coll.getName(),
            });
            assert.commandWorked(coll.insertOne({_id: "good", a: 1}));
            cst.assertNextChangesEqual({
                cursor: resumed,
                expectedChanges: [
                    {
                        operationType: "insert",
                        ns: {db: testDB.getName(), coll: coll.getName()},
                        documentKey: {_id: "good"},
                        fullDocument: {_id: "good", a: 1},
                        converted: 1,
                    },
                ],
            });
        });
        assert.eq(delta, kNoneCounted);
    });

    it("does not count error events swallowed before the client's resume token", function () {
        const cursor = cst.startWatchingChanges({
            pipeline: [{$changeStream: {showErrorsAsEvents: true}}, ...kPoisonPipeline],
            collection: coll.getName(),
        });
        // Two failing events in one transaction: they share a cluster time.
        const session = testDB.getMongo().startSession();
        const sessionColl = session.getDatabase(testDB.getName()).getCollection(coll.getName());
        session.startTransaction();
        assert.commandWorked(sessionColl.insertOne({_id: "poison1", a: "not-a-number"}));
        assert.commandWorked(sessionColl.insertOne({_id: "poison2", a: "not-a-number"}));
        assert.commandWorked(session.commitTransaction_forTesting());
        session.endSession();
        const errorEvents = [cst.getOneChange(cursor), cst.getOneChange(cursor)];
        for (const errorEvent of errorEvents) {
            assert.eq(errorEvent.operationType, "error", "expected an error event", {errorEvent});
        }

        // Resuming from the second error event re-runs both failing events: the first is before
        // the client's token, the second is the token itself.
        const delta = convertedDeltaAcrossCluster(testDB, routers, () => {
            const resumed = cst.startWatchingChanges({
                pipeline: [
                    {$changeStream: {showErrorsAsEvents: true, resumeAfter: errorEvents[1]._id}},
                    ...kPoisonPipeline,
                ],
                collection: coll.getName(),
            });
            assert.commandWorked(coll.insertOne({_id: "good", a: 1}));
            cst.assertNextChangesEqual({
                cursor: resumed,
                expectedChanges: [
                    {
                        operationType: "insert",
                        ns: {db: testDB.getName(), coll: coll.getName()},
                        documentKey: {_id: "good"},
                        fullDocument: {_id: "good", a: 1},
                        converted: 1,
                    },
                ],
            });
        });
        assert.eq(delta, kNoneCounted);
    });

    it("counts a filtered-token resume gap once", function () {
        const unfiltered = coll.watch([]);
        assert.commandWorked(coll.insertOne({_id: "filteredOut", a: 1}));
        assert.soon(() => unfiltered.hasNext());
        const token = unfiltered.next()._id;
        unfiltered.close();
        assert.commandWorked(coll.insertOne({_id: "kept", a: 2}));

        const delta = convertedDeltaAcrossCluster(testDB, routers, () => {
            const resumed = cst.startWatchingChanges({
                pipeline: [
                    {$changeStream: {showErrorsAsEvents: true, resumeAfter: token}},
                    {$match: {"fullDocument.a": 2}},
                ],
                collection: coll.getName(),
            });
            cst.assertNextChangesEqual({
                cursor: resumed,
                expectedChanges: [
                    {
                        operationType: "error",
                        error: {
                            source: "resume-gap",
                            code: ErrorCodes.ChangeStreamResumedTokenFilteredOut,
                        },
                    },
                    {
                        operationType: "insert",
                        ns: {db: testDB.getName(), coll: coll.getName()},
                        documentKey: {_id: "kept"},
                        fullDocument: {_id: "kept", a: 2},
                    },
                ],
            });
        });
        assert.eq(delta, {...kNoneCounted, changeStreamResumedTokenFilteredOut: 1});
    });

    describe("oversized events", function () {
        const changeStreamSpec = {
            fullDocument: "updateLookup",
            fullDocumentBeforeChange: "whenAvailable",
            showErrorsAsEvents: true,
        };

        beforeEach(function () {
            assert.commandWorked(coll.insertOne({_id: "large", a: "x".repeat(kLargeStringSize)}));
        });

        function updateToOversized() {
            assert.commandWorked(
                coll.updateOne({_id: "large"}, {$set: {a: "y".repeat(kLargeStringSize)}}),
            );
        }

        it("counts an oversized event once", function () {
            const delta = convertedDeltaAcrossCluster(testDB, routers, () => {
                const cursor = cst.startWatchingChanges({
                    pipeline: [{$changeStream: changeStreamSpec}],
                    collection: coll.getName(),
                });
                updateToOversized();
                cst.assertNextChangesEqual({
                    cursor,
                    expectedChanges: [
                        {
                            operationType: "error",
                            ns: {db: testDB.getName(), coll: coll.getName()},
                            documentKey: {_id: "large"},
                            error: {source: "oversized-event"},
                        },
                    ],
                });
            });
            assert.eq(delta, {...kNoneCounted, bsonObjectTooLarge: 1});
        });

        it("does not count an oversized error event swallowed at the client's resume token", function () {
            const cursor = cst.startWatchingChanges({
                pipeline: [{$changeStream: changeStreamSpec}],
                collection: coll.getName(),
            });
            updateToOversized();
            // A raw read: the error event's resume token is needed to resume from below.
            const errorEvent = cst.getOneChange(cursor);
            assert.eq(errorEvent.operationType, "error", "expected an error event", {errorEvent});
            assert.eq(errorEvent.error.source, "oversized-event", {errorEvent});

            // Resuming from the error event rebuilds it, but it is the client's token.
            const delta = convertedDeltaAcrossCluster(testDB, routers, () => {
                const resumed = cst.startWatchingChanges({
                    pipeline: [{$changeStream: {...changeStreamSpec, resumeAfter: errorEvent._id}}],
                    collection: coll.getName(),
                });
                assert.commandWorked(coll.insertOne({_id: "good", a: 1}));
                cst.assertNextChangesEqual({
                    cursor: resumed,
                    expectedChanges: [
                        {
                            operationType: "insert",
                            ns: {db: testDB.getName(), coll: coll.getName()},
                            documentKey: {_id: "good"},
                            fullDocument: {_id: "good", a: 1},
                        },
                    ],
                });
            });
            assert.eq(delta, kNoneCounted);
        });
    });
});
