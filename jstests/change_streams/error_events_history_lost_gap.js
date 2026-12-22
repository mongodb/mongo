/**
 * Tests that a change stream opted in with 'showErrorsAsEvents' reports lost oplog history as a
 * resumable operationType:"error" resume-gap event, rather than failing with
 * ChangeStreamHistoryLost, when the position it is opened at has rolled off the oplog of a replica
 * set, followed by the events which survived the rollover, and that an open stream whose position
 * rolls off fails with a resumable error.
 *
 * Rolling over the oplog is not covered for a sharded cluster through a router yet, as it requires
 * targeting the oplog of each shard. The test rolls over the oplog of the node it is connected to,
 * which is the primary of a replica set or, with a direct connection, of a shard.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   assumes_against_mongod_not_mongos,
 *   assumes_read_preference_unchanged,
 *   requires_fcv_91,
 *   requires_majority_read_concern,
 *   requires_replication,
 *   uses_change_streams,
 * ]
 */
import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {isClusterNode} from "jstests/concurrency/fsm_workload_helpers/server_types.js";
import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import {
    isDisagg,
    skipTestIfSizeBasedOplogTruncationDisabled,
} from "jstests/libs/oplog_truncation_util.js";
import {
    assertGetMoreFailsWithExpectedError,
    ChangeStreamTest,
    ChangeStreamWatchMode,
    isResumableChangeStreamError,
    kErrorsAsEventsOptIn,
    rollOplogPast,
    waitForOplogTruncationToSettle,
    watchModeToString,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";
import {getFirstOplogEntry, getLatestOp} from "jstests/replsets/rslib.js";

skipTestIfErrorsAsEventsDisabled(db);

// This test relies on marker-based oplog truncation, which may be disabled in disagg.
// TODO(SERVER-125068) remove this once this feature flag is deleted
skipTestIfSizeBasedOplogTruncationDisabled(db.getMongo(), () => {});

// The retention is only reported when it is non-zero.
function getOplogMinRetentionHours(conn) {
    const res = assert.commandWorked(conn.adminCommand({serverStatus: 1}));
    return res.oplogTruncation?.oplogMinRetentionHours ?? 0;
}

// The ways to open a stream at a position given by an event.
const kStartPositions = [
    {name: "resumeAfter", specFromEvent: (event) => ({resumeAfter: event._id}), hasToken: true},
    {name: "startAfter", specFromEvent: (event) => ({startAfter: event._id}), hasToken: true},
    {
        name: "startAtOperationTime",
        specFromEvent: (event) => ({startAtOperationTime: event.clusterTime}),
        // The gap is addressed by a high-water-mark token for the time, which is not known.
        hasToken: false,
    },
];

describe("A change stream which shows errors as events", function () {
    const primary = db.getMongo();
    const testDB = db.getSiblingDB(jsTestName());
    let testColl;
    let fillerColl;
    let cst;
    let shardingState;
    let originalRetentionHours;
    let loweredRetention = false;

    before(function () {
        shardingState = assert.commandWorked(primary.adminCommand({shardingState: 1}));
        // Disagg retains 24h of oplog by default, so the oplog would never roll over in the test.
        originalRetentionHours = getOplogMinRetentionHours(primary);
        loweredRetention = isDisagg(primary) && originalRetentionHours > 0;
        if (loweredRetention) {
            assert.commandWorked(
                primary.adminCommand({replSetResizeOplog: 1, minRetentionHours: 0.000001}),
            );
        }
        testColl = assertDropAndRecreateCollection(testDB, "test");
        // The oplog is rolled with writes to another collection, so that none of the rolling writes
        // is an event of the streams under test.
        fillerColl = assertDropAndRecreateCollection(testDB, "filler");
        cst = new ChangeStreamTest(testDB);
    });

    afterEach(function () {
        cst.cleanUp();
    });

    after(function () {
        try {
            testDB.dropDatabase();
        } finally {
            if (loweredRetention) {
                assert.commandWorked(
                    primary.adminCommand({
                        replSetResizeOplog: 1,
                        minRetentionHours: originalRetentionHours,
                    }),
                );
            }
        }
    });

    // The event expected for an insert of {_id: id}.
    function insertEvent(id) {
        return {
            documentKey: {_id: id},
            fullDocument: {_id: id},
            ns: {db: testDB.getName(), coll: testColl.getName()},
            operationType: "insert",
        };
    }

    describe("opened at a position which rolled off the oplog", function () {
        let positionEvent;
        let earliestOplogTimestamp;

        before(function () {
            const stream = cst.startWatchingChanges({
                pipeline: [{$changeStream: kErrorsAsEventsOptIn}],
                collection: testColl.getName(),
            });
            assert.commandWorked(testColl.insert({_id: 1}));
            assert.commandWorked(testColl.insert({_id: 2}));
            [, positionEvent] = cst.assertNextChangesEqual({
                cursor: stream,
                expectedChanges: [insertEvent(1), insertEvent(2)],
            });

            // Roll the whole oplog over, so the position's entry is no longer present.
            rollOplogPast(primary, fillerColl, getLatestOp(primary).ts);
            // Truncation keeps running in the background after the rollover, so wait for the first
            // oplog entry which the gap reports to stop advancing.
            waitForOplogTruncationToSettle(primary);
            earliestOplogTimestamp = getFirstOplogEntry(primary, {readConcern: "majority"}).ts;
            assert.gt(earliestOplogTimestamp, positionEvent.clusterTime);
        });

        // The resume gap expected for a stream opened at 'positionEvent', when the first entry of the
        // oplog is at 'earliestOplogTimestamp'.
        function expectedResumeGap(hasToken, earliestOplogTimestamp) {
            const expectedGap = {
                operationType: "error",
                clusterTime: positionEvent.clusterTime,
                error: {
                    source: "resume-gap",
                    code: ErrorCodes.ChangeStreamHistoryLost,
                    codeName: "ChangeStreamHistoryLost",
                    message: "resume point predates the earliest available oplog entry",
                    earliestOplogTimestamp: earliestOplogTimestamp,
                    // An ordinary resume scans from the resume point and is not a lookback.
                    scanStartTimestamp: positionEvent.clusterTime,
                    lookback: false,
                    // A node of a sharded cluster (e.g. a direct shard connection) identifies the
                    // shard in the event. A plain replica set has no shard, so there is no
                    // 'shardId'.
                    ...(isClusterNode(db)
                        ? {
                              shardId: assert.commandWorked(db.adminCommand({shardingState: 1}))
                                  .shardName,
                          }
                        : {}),
                    skippedClusterTimeRange: {
                        from: positionEvent.clusterTime,
                        to: earliestOplogTimestamp,
                    },
                },
            };
            if (shardingState.enabled) {
                // A shard names itself in the gap, whereas a replica set has no 'shardId'.
                expectedGap.error.shardId = shardingState.shardName;
            }
            if (hasToken) {
                // The event is addressed by the client's requested resume token.
                expectedGap._id = positionEvent._id;
            }
            return expectedGap;
        }

        function openStreamAt(spec, aggregateOptions = {}) {
            return cst.startWatchingChanges({
                pipeline: [{$changeStream: {...kErrorsAsEventsOptIn, ...spec}}],
                aggregateOptions,
                collection: testColl.getName(),
            });
        }

        for (const {name, specFromEvent, hasToken} of kStartPositions) {
            it(`reports lost history as a resume gap with ${name}`, function () {
                const stream = openStreamAt(specFromEvent(positionEvent), {cursor: {batchSize: 0}});
                cst.assertNextChangesEqual({
                    cursor: stream,
                    expectedChanges: [expectedResumeGap(hasToken, earliestOplogTimestamp)],
                });
            });
        }

        for (const watchMode of [ChangeStreamWatchMode.kDb, ChangeStreamWatchMode.kCluster]) {
            it(`reports lost history as a resume gap on a ${watchModeToString(watchMode)} stream`, function () {
                const modeCst = new ChangeStreamTest(
                    ChangeStreamTest.getDBForChangeStream(watchMode, testDB),
                );
                try {
                    const stream = modeCst.startWatchingChanges({
                        pipeline: [
                            {
                                $changeStream: modeCst.getChangeStreamStage(
                                    watchMode,
                                    positionEvent._id,
                                    undefined,
                                    kErrorsAsEventsOptIn,
                                ),
                            },
                        ],
                        collection: 1,
                        aggregateOptions: {cursor: {batchSize: 0}},
                    });
                    modeCst.assertNextChangesEqual({
                        cursor: stream,
                        expectedChanges: [expectedResumeGap(true, earliestOplogTimestamp)],
                    });
                } finally {
                    modeCst.cleanUp();
                }
            });
        }

        for (const {name, specFromEvent} of kStartPositions) {
            it(`fails a stream which is not opted in with ChangeStreamHistoryLost with ${name}`, function () {
                assert.commandFailedWithCode(
                    testDB.runCommand({
                        aggregate: testColl.getName(),
                        pipeline: [{$changeStream: specFromEvent(positionEvent)}],
                        cursor: {},
                    }),
                    ErrorCodes.ChangeStreamHistoryLost,
                );
            });
        }

        describe("once events survive the rollover", function () {
            // The oplog is truncated further by the events which survive, so it starts later.
            let earliestAfterSurvivors;

            before(function () {
                assert.commandWorked(testColl.insert({_id: "survivor1"}));
                assert.commandWorked(testColl.insert({_id: "survivor2"}));
                // Truncation keeps running in the background after the rollover, so wait for the
                // first oplog entry which the gap reports to stop advancing.
                waitForOplogTruncationToSettle(primary);
                earliestAfterSurvivors = getFirstOplogEntry(primary, {
                    readConcern: "majority",
                }).ts;
            });

            for (const {name, specFromEvent, hasToken} of kStartPositions) {
                it(`returns one gap, then the surviving events, with ${name}`, function () {
                    const stream = openStreamAt(specFromEvent(positionEvent));
                    cst.assertNextChangesEqual({
                        cursor: stream,
                        expectedChanges: [
                            expectedResumeGap(hasToken, earliestAfterSurvivors),
                            insertEvent("survivor1"),
                            insertEvent("survivor2"),
                        ],
                    });
                });
            }

            it("returns the same gap when resumed from the gap's _id", function () {
                const first = openStreamAt({resumeAfter: positionEvent._id});
                const [gap] = cst.assertNextChangesEqual({
                    cursor: first,
                    expectedChanges: [expectedResumeGap(true, earliestAfterSurvivors)],
                });

                const second = openStreamAt({resumeAfter: gap._id});
                cst.assertNextChangesEqual({
                    cursor: second,
                    expectedChanges: [gap, insertEvent("survivor1"), insertEvent("survivor2")],
                });
            });
        });
    });

    it("fails an open stream whose position rolled off with a resumable error", function () {
        const stream = cst.startWatchingChanges({
            pipeline: [{$changeStream: kErrorsAsEventsOptIn}],
            collection: testColl.getName(),
        });
        assert.commandWorked(testColl.insert({_id: "open"}));
        cst.assertNextChangesEqual({cursor: stream, expectedChanges: [insertEvent("open")]});

        rollOplogPast(primary, fillerColl, getLatestOp(primary).ts);

        // The rollover is not reported as an event: the driver reopens the stream from its last
        // token, which then reports the gap.
        const failure = assertGetMoreFailsWithExpectedError({
            db: testDB,
            cursorId: stream.id,
            collName: testColl.getName(),
            expectedError: (error) => error.code === ErrorCodes.RetryChangeStream,
            msg: "Expected the getMore to fail with RetryChangeStream after the rollover",
        });
        assert(isResumableChangeStreamError(failure), "Expected a resumable error", {failure});
        assert(!failure.hasOwnProperty("cursor"), "Expected no error event", {failure});
    });
});
