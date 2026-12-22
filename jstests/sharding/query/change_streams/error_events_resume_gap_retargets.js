/**
 * Tests that a change stream which crosses a resume gap keeps returning events after the watched
 * collection moved to another shard.
 *
 * The collection starts on shard0 only and is then moved to shard1. If shard0's oplog rolls over
 * after the move, the control events which would retarget a v2 stream to shard1 are lost. Shard0
 * then reports a resume gap, and the stream must still find its way to shard1 instead of staying on
 * shard0 and never returning another event. This holds both for a stream resumed from a token taken
 * before the move, and for a stream left open across the rollover, which fails with a resumable
 * error and is reopened from its last resume token, as a driver would. A v1 stream, which reads from
 * every shard, is checked too.
 *
 * A v2 stream opened before the watched database exists waits in the DbAbsent state on the config
 * server, so a rollover of the config server's oplog surfaces as a resume gap there. The tests at
 * the bottom cover the two outcomes of the gap-driven retargeting in that state: nothing placed at
 * the boundary keeps the stream DbAbsent, and a namespace created inside the gap makes it DbPresent.
 *
 * @tags: [
 *   do_not_run_in_whole_db_passthrough,
 *   do_not_run_in_whole_cluster_passthrough,
 *   config_shard_incompatible,
 *   incompatible_aubsan,
 *   does_not_support_stepdowns,
 *   featureFlagChangeStreamEmitErrorEvents,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   requires_fcv_91,
 *   requires_majority_read_concern,
 *   requires_sharding,
 *   uses_change_streams,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {
    isDisagg,
    skipTestIfSizeBasedOplogTruncationDisabled,
} from "jstests/libs/oplog_truncation_util.js";
import {
    assertChangeStreamEventsEq,
    assertCollDataDistribution,
    assertOpenCursors,
    canonicalizeEventForTesting,
    ChangeStreamTest,
    collectUntil,
    cursorCommentFilter,
    rollOplogPast,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {getFirstOplogEntry, getLatestOp} from "jstests/replsets/rslib.js";
import {removeShard} from "jstests/sharding/libs/remove_shard_util.js";

// This test relies on the placement history cleaner, which does not currently support
// authentication-enabled clusters.
if (TestData.auth) {
    jsTest.log.info("Skipping: auth is enabled");
    quit();
}

// The timestamps and resume token of a resume-gap event depend on the rollover, so only its
// identifying fields are compared, and the presence of the timestamp the router retargets at.
function canonicalizeEvent(event, expected) {
    if (event.operationType !== "error") {
        return canonicalizeEventForTesting(event, expected);
    }
    assert(
        event.error.earliestOplogTimestamp instanceof Timestamp,
        "Expected an earliestOplogTimestamp",
        {event},
    );
    const {source, code, shardId} = event.error;
    return {operationType: event.operationType, error: {source, code, shardId}};
}

// Rolls the oplog of 'primary' past every entry written so far, then stops truncation by raising
// the retention, so the oplog's start does not move until the next call. Truncation otherwise keeps
// advancing in the background long after the rollover.
function rollOplogAndFreeze(primary, fillerColl) {
    assert.commandWorked(
        primary.adminCommand({replSetResizeOplog: 1, minRetentionHours: 0.000001}),
    );
    rollOplogPast(primary, fillerColl, getLatestOp(primary).ts);
    assert.commandWorked(primary.adminCommand({replSetResizeOplog: 1, minRetentionHours: 24}));
    // Wait out a truncation which was already running when the retention was raised.
    let previous;
    assert.soon(() => {
        const current = getFirstOplogEntry(primary, {readConcern: "majority"}).ts;
        const settled = previous !== undefined && bsonWoCompare(previous, current) === 0;
        previous = current;
        return settled;
    }, "Oplog truncation did not stop");
}

describe("A change stream crossing a resume gap which hides a move", function () {
    let st;
    let db;
    let fillerColl;
    let collCounter = 0;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            mongos: 1,
            rs: {
                nodes: 1,
                // A 1MB oplog without time-based retention, so the oplog can be rolled over quickly.
                oplogSize: 1,
                oplogMinRetentionHours: 0.000001,
                syncdelay: 1,
                setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
            },
            other: {enableBalancer: false},
        });

        // This test relies on marker-based oplog truncation, which may be disabled in disagg.
        // TODO(SERVER-125068) remove this once this feature flag is deleted.
        skipTestIfSizeBasedOplogTruncationDisabled(st.rs0.getPrimary(), () => st.stop());

        // Sharded DSC is not supported yet: the SLS backend cannot sustain the oplog-rollover
        // machinery this file relies on.
        if (isDisagg(st.rs0.getPrimary())) {
            jsTest.log.info("Skipping: sharded DSC is not supported");
            st.stop();
            quit();
        }

        db = st.s.getDB(jsTestName());
        assert.commandWorked(
            db.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
        );

        // The oplog of shard0 is rolled with writes to a collection in another database, so that
        // none of the rolling writes is an event of the streams under test.
        const fillerDB = st.s.getDB(jsTestName() + "_filler");
        assert.commandWorked(
            fillerDB.adminCommand({
                enableSharding: fillerDB.getName(),
                primaryShard: st.shard0.shardName,
            }),
        );
        fillerColl = fillerDB.filler;
    });

    after(function () {
        st.stop();
    });

    // Each placement creates a new collection on shard0 only, and returns it together with a
    // function which moves it to shard1 only.
    const kPlacements = {
        moveChunk: () => {
            const coll = db["coll_" + collCounter++];
            assert.commandWorked(
                st.s.adminCommand({shardCollection: coll.getFullName(), key: {_id: 1}}),
            );
            const move = () =>
                assert.commandWorked(
                    st.s.adminCommand({
                        moveChunk: coll.getFullName(),
                        find: {_id: 0},
                        to: st.shard1.shardName,
                        _waitForDelete: true,
                    }),
                );
            return {coll, move};
        },
        moveCollection: () => {
            const coll = db["coll_" + collCounter++];
            assert.commandWorked(
                db.runCommand({
                    createUnsplittableCollection: coll.getName(),
                    dataShard: st.shard0.shardName,
                }),
            );
            const move = () =>
                assert.commandWorked(
                    st.s.adminCommand({
                        moveCollection: coll.getFullName(),
                        toShard: st.shard1.shardName,
                    }),
                );
            return {coll, move};
        },
    };

    // The v2 read modes, and v1 for comparison: a v1 stream reads from every shard, so it needs no
    // retargeting to follow a move.
    const kReaders = {
        "v2 strict": {version: "v2", ignoreRemovedShards: false},
        "v2 ignoreRemovedShards": {version: "v2", ignoreRemovedShards: true},
        "v1": {version: "v1"},
    };

    function insertEvent(coll, id) {
        return {
            documentKey: {_id: id},
            fullDocument: {_id: id},
            ns: {db: db.getName(), coll: coll.getName()},
            operationType: "insert",
        };
    }

    const crossProduct = () => {
        const cases = [];
        for (const [reader, readerSpec] of Object.entries(kReaders)) {
            for (const placement of Object.keys(kPlacements)) {
                for (const rollShard0Oplog of [false, true]) {
                    cases.push({reader, readerSpec, placement, rollShard0Oplog});
                }
            }
        }
        return cases;
    };

    for (const {reader, readerSpec, placement, rollShard0Oplog} of crossProduct()) {
        const crossing = rollShard0Oplog ? "across a resume gap" : "through the control events";
        const name = `${reader}: follows a ${placement} ${crossing}`;

        it(name, function () {
            const {coll, move} = kPlacements[placement]();
            const changeStream = {...readerSpec, showErrorsAsEvents: true};
            const openCursorComment = "resume_gap_retargets_open";
            const resumedCursorComment = "resume_gap_retargets_resumed";

            withChangeStreamTest(
                db,
                (cst) => {
                    // A stream which reads an insert, then stays open across the move and
                    // the rollover.
                    const openCursor = cst.startWatchingChanges({
                        pipeline: [{$changeStream: changeStream}],
                        collection: coll,
                        aggregateOptions: {comment: openCursorComment},
                    });
                    assert.commandWorked(coll.insert({_id: 1}));
                    const [resumeEvent] = cst.assertNextChangesEqual({
                        cursor: openCursor,
                        expectedChanges: [insertEvent(coll, 1)],
                    });

                    move();
                    if (rollShard0Oplog) {
                        rollOplogAndFreeze(st.rs0.getPrimary(), fillerColl);
                    }

                    // A stream resumed from the insert, before the move.
                    const resumedCursor = cst.startWatchingChanges({
                        pipeline: [
                            {
                                $changeStream: {
                                    ...changeStream,
                                    resumeAfter: resumeEvent._id,
                                },
                            },
                        ],
                        collection: coll,
                        aggregateOptions: {comment: resumedCursorComment, cursor: {batchSize: 0}},
                    });

                    assert.commandWorked(coll.insert({_id: 2}));
                    assert.commandWorked(coll.insert({_id: 3}));

                    // All data now lives on shard1, so the inserts below can only be
                    // returned by a stream which reads from shard1.
                    assertCollDataDistribution(db, coll, [
                        [st.shard0, 0],
                        [st.shard1, 3],
                    ]);

                    const inserts = [insertEvent(coll, 2), insertEvent(coll, 3)];
                    const resumeGap = {
                        operationType: "error",
                        error: {
                            source: "resume-gap",
                            code: ErrorCodes.ChangeStreamHistoryLost,
                            shardId: st.shard0.shardName,
                        },
                    };
                    cst.assertNextChangesEqual({
                        cursor: resumedCursor,
                        expectedChanges: [...(rollShard0Oplog ? [resumeGap] : []), ...inserts],
                    });
                    // After the rollover, the open stream fails with a resumable error, is
                    // reopened by ChangeStreamTest from its last resume token, and then
                    // reports the same gap.
                    cst.assertNextChangesEqual({
                        cursor: openCursor,
                        expectedChanges: [...(rollShard0Oplog ? [resumeGap] : []), ...inserts],
                    });

                    if (reader !== "v1") {
                        // Both v2 streams have retargeted by now: the set of shards holding each
                        // stream's cursor is another proof that it follows the collection to
                        // shard1.
                        assertOpenCursors(
                            st,
                            [st.shard1.shardName],
                            /*expectedConfigCursor=*/ false,
                            cursorCommentFilter(openCursorComment),
                        );
                        assertOpenCursors(
                            st,
                            [st.shard1.shardName],
                            /*expectedConfigCursor=*/ false,
                            cursorCommentFilter(resumedCursorComment),
                        );
                    }
                },
                {eventModifier: canonicalizeEvent},
            );
        });
    }
});

// Opens a change stream with 'showErrorsAsEvents' on 'coll'. ChangeStreamTest reopens it from its
// last resume token on a resumable error, as a driver would. The optional 'comment' tags the
// stream's cursors, for the cursor-based assertions.
function openStream(cst, coll, spec, comment) {
    return cst.startWatchingChanges({
        pipeline: [{$changeStream: {...spec, showErrorsAsEvents: true}}],
        collection: coll,
        aggregateOptions: {cursor: {batchSize: 0}, ...(comment && {comment})},
    });
}

// Reads 'cursor' until the insert of 'untilId'. Returns the events read, including that insert, as
// the _id of inserted documents and the code and shard of error events.
function readUntil(cst, cursor, untilId) {
    return collectUntil(cst, cursor, (event) => event.documentKey?._id === untilId).map((event) =>
        event.operationType === "error"
            ? `error(${event.error.codeName}, shardId=${event.error.shardId})`
            : event.documentKey._id,
    );
}

describe("A change stream with 'showErrorsAsEvents' when the watched collection's shard is removed", function () {
    // One fresh cluster per case: a shard removal cannot be undone.
    function withCluster(fn) {
        const st = new ShardingTest({
            shards: 1,
            mongos: 1,
            config: 1,
            configOptions: {
                setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
            },
            rs: {nodes: 1, setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1}},
            other: {enableBalancer: false},
        });
        // The collection lives on this extra shard, which the case then removes.
        const removedRS = new ReplSetTest({
            name: "removedShard",
            nodes: 1,
            nodeOptions: {
                shardsvr: "",
                setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
            },
        });
        removedRS.startSet();
        removedRS.initiate();
        try {
            assert.commandWorked(
                st.s.adminCommand({addShard: removedRS.getURL(), name: "removedShard"}),
            );
            const db = st.s.getDB(jsTestName());
            const coll = db.test;
            assert.commandWorked(
                db.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
            );
            assert.commandWorked(
                db.runCommand({
                    createUnsplittableCollection: coll.getName(),
                    dataShard: "removedShard",
                }),
            );

            // The resume token, of an insert on the shard which is going to be removed.
            const tokenEvent = withChangeStreamTest(db, (cst) => {
                const cursor = openStream(cst, coll, {version: "v1"});
                assert.commandWorked(coll.insert({_id: "1-token"}));
                return collectUntil(cst, cursor, () => true)[0];
            });

            withChangeStreamTest(db, (cst) =>
                fn({st, removedRS, db, coll, cst, resumeToken: tokenEvent._id}),
            );
        } finally {
            st.stop();
            removedRS.stopSet();
        }
    }

    // Moves the collection off the extra shard, removes the shard and shuts it down, then inserts
    // the sentinel on the remaining shard.
    function removeCollectionShard({st, coll}) {
        assert.commandWorked(coll.insert({_id: "2-on-removed-shard"}));
        assert.commandWorked(
            st.s.adminCommand({moveCollection: coll.getFullName(), toShard: st.shard0.shardName}),
        );
        assert.commandWorked(coll.insert({_id: "3-after-move"}));
        removeShard(st, "removedShard");
        assert.commandWorked(coll.insert({_id: "4-after-removal"}));
    }

    it("v1: resuming from a token which predates a shard removal fails", function () {
        withCluster((ctx) => {
            removeCollectionShard(ctx);
            const {db, coll, resumeToken} = ctx;

            // The stream opens on the shards registered now, so it cannot know what the removed
            // shard held: it fails loudly, even with the opt-in.
            ChangeStreamTest.assertChangeStreamThrowsCode({
                db,
                collName: coll.getName(),
                pipeline: [
                    {
                        $changeStream: {
                            version: "v1",
                            showErrorsAsEvents: true,
                            resumeAfter: resumeToken,
                        },
                    },
                ],
                expectedCode: ErrorCodes.ChangeStreamHistoryLost,
            });
        });
    });

    it("v1: an open stream whose shard is removed keeps returning events", function () {
        withCluster((ctx) => {
            const {coll, cst} = ctx;
            const cursor = openStream(cst, coll, {version: "v1"});
            assert.commandWorked(coll.insert({_id: "1b"}));
            assert.eq(readUntil(cst, cursor, "1b"), ["1b"]);

            removeCollectionShard(ctx);
            const seen = readUntil(cst, cursor, "4-after-removal");

            // The removal is not a loss for this stream: the collection's data drained off the
            // removed shard before the removal, and the cursors on the remaining shards are
            // unaffected. The stream keeps returning events without an error or a gap.
            assert.eq(seen, ["2-on-removed-shard", "3-after-move", "4-after-removal"], {seen});
        });
    });

    it("v2 strict: resuming from a token which predates a shard removal fails", function () {
        withCluster((ctx) => {
            removeCollectionShard(ctx);
            const {db, coll, resumeToken} = ctx;

            // The contract of strict mode: fail when a required shard was removed. The opt-in does
            // not override it.
            ChangeStreamTest.assertChangeStreamThrowsCode({
                db,
                collName: coll.getName(),
                pipeline: [
                    {
                        $changeStream: {
                            version: "v2",
                            // Pin strict mode: the ignore-removed-shards suite override would
                            // otherwise flip this stream to ignore mode.
                            ignoreRemovedShards: false,
                            showErrorsAsEvents: true,
                            resumeAfter: resumeToken,
                        },
                    },
                ],
                expectedCode: ErrorCodes.ShardRemovedError,
            });
        });
    });

    it("v2 ignoreRemovedShards: resuming reports the removed shard with a gap and continues", function () {
        withCluster((ctx) => {
            removeCollectionShard(ctx);
            const {coll, cst, resumeToken} = ctx;
            const cursor = openStream(cst, coll, {
                version: "v2",
                ignoreRemovedShards: true,
                resumeAfter: resumeToken,
            });
            const seen = readUntil(cst, cursor, "4-after-removal");

            // The mode ignores removed shards, and the token's event lived on the removed shard, so
            // the skipped history is reported with a gap event.
            assert.eq(
                seen,
                [
                    "error(ChangeStreamResumedTokenFilteredOut, shardId=undefined)",
                    "3-after-move",
                    "4-after-removal",
                ],
                {seen},
            );
        });
    });
});

describe("A v1 change stream which crosses a resume gap hiding a shard addition", function () {
    // The resume gap hides the shard addition: the stream must read the added shard's events once
    // it resumes, which the topology stage's reaction to the resume gap ensures.
    it("v1: reads the events of a shard added inside the gap", function () {
        const noops = {writePeriodicNoops: true, periodicNoopIntervalSecs: 1};
        const st = new ShardingTest({
            shards: 1,
            mongos: 1,
            config: 1,
            configOptions: {setParameter: noops},
            rs: {
                nodes: 1,
                oplogSize: 1,
                oplogMinRetentionHours: 0.000001,
                syncdelay: 1,
                setParameter: noops,
            },
            other: {enableBalancer: false},
        });
        const addedRS = new ReplSetTest({
            name: "addedShard",
            nodes: 1,
            nodeOptions: {shardsvr: "", setParameter: noops},
        });
        addedRS.startSet();
        addedRS.initiate();
        try {
            const db = st.s.getDB(jsTestName());
            const coll = db.test;
            assert.commandWorked(
                db.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
            );

            // The resume token, of an insert on shard0.
            const tokenEvent = withChangeStreamTest(db, (cst) => {
                const cursor = openStream(cst, coll, {version: "v1"});
                assert.commandWorked(coll.insert({_id: "token"}));
                return collectUntil(cst, cursor, () => true)[0];
            });

            // Add the shard and move the collection to it: the additions land inside the range
            // which is about to be lost.
            assert.commandWorked(
                st.s.adminCommand({addShard: addedRS.getURL(), name: "addedShard"}),
            );
            assert.commandWorked(
                st.s.adminCommand({moveCollection: coll.getFullName(), toShard: "addedShard"}),
            );
            assert.commandWorked(coll.insert({_id: "on-added-shard"}));

            rollOplogAndFreeze(st.rs0.getPrimary(), st.rs0.getPrimary().getDB("filler").filler);
            const floor = getFirstOplogEntry(st.rs0.getPrimary(), {readConcern: "majority"}).ts;
            assert.gt(
                bsonWoCompare(floor, tokenEvent.clusterTime),
                0,
                "Expected the resume point pruned",
            );

            assert.commandWorked(coll.insert({_id: "sentinel"}));

            // Resuming reports the gap (shard0's oplog was pruned) and delivers the events of the
            // shard added inside the gap.
            const seen = withChangeStreamTest(db, (cst) =>
                readUntil(
                    cst,
                    openStream(cst, coll, {version: "v1", resumeAfter: tokenEvent._id}),
                    "sentinel",
                ),
            );
            assert.eq(
                seen,
                [
                    `error(ChangeStreamHistoryLost, shardId=${st.shard0.shardName})`,
                    "on-added-shard",
                    "sentinel",
                ],
                {seen},
            );
        } finally {
            st.stop();
            addedRS.stopSet();
        }
    });
});

// Does a stream resuming across a gap see the events of a shard added inside the gap, or are they
// skipped because the router cannot go back in time? The gap event only reports the history lost
// on the shard whose oplog rolled over (shard0), not on the added shard, so the outcome determines
// whether the added shard's events in (resumePoint, gap] are delivered or silently skipped.
describe("A v1 change stream resuming across a gap which hides a shard addition", function () {
    const noops = {writePeriodicNoops: true, periodicNoopIntervalSecs: 1};
    let st;
    let addedRS;

    before(function () {
        st = new ShardingTest({
            shards: 1,
            mongos: 1,
            config: 1,
            configOptions: {setParameter: noops},
            rs: {nodes: 1, oplogSize: 1, syncdelay: 1, setParameter: noops},
            other: {enableBalancer: false},
        });
        addedRS = new ReplSetTest({
            name: "addedShard",
            nodes: 1,
            nodeOptions: {shardsvr: "", setParameter: noops},
        });
        addedRS.startSet();
        addedRS.initiate();
    });

    after(function () {
        st.stop();
        addedRS.stopSet();
    });

    it("v1: resuming from before the addition", function () {
        const db = st.s.getDB(jsTestName());
        const coll = db.test;
        assert.commandWorked(
            db.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
        );

        withChangeStreamTest(db, (cst) => {
            // 1 shard, 1 insert A, and a token from before the addition.
            const cursor = openStream(cst, coll, {version: "v1"});
            assert.commandWorked(coll.insert({_id: "A"}));
            const [tokenEvent] = collectUntil(cst, cursor, () => true);

            // - add new shard B, do an insert B (the move places the collection on the new shard),
            // - roll over the oplog of shard A, but not shard B's,
            // - insert C.
            assert.commandWorked(
                st.s.adminCommand({addShard: addedRS.getURL(), name: "addedShard"}),
            );
            assert.commandWorked(
                st.s.adminCommand({moveCollection: coll.getFullName(), toShard: "addedShard"}),
            );
            assert.commandWorked(coll.insert({_id: "B"}));

            const shard0Primary = st.rs0.getPrimary();
            rollOplogAndFreeze(shard0Primary, shard0Primary.getDB("filler").filler);
            const floor = getFirstOplogEntry(shard0Primary, {readConcern: "majority"}).ts;
            assert.gt(
                bsonWoCompare(floor, tokenEvent.clusterTime),
                0,
                "Expected the resume point pruned",
            );

            assert.commandWorked(coll.insert({_id: "C"}));

            // - resume from the previous point and make sure we see the gap and C. Whether B is
            // delivered is what this test observes: its event lives in the window which shard0
            // lost, but on a shard which still has it.
            const seen = collectUntil(
                cst,
                openStream(cst, coll, {version: "v1", resumeAfter: tokenEvent._id}),
                (event) => event.documentKey?._id === "C",
            );
            assertChangeStreamEventsEq(
                seen,
                [
                    {
                        operationType: "error",
                        error: {
                            source: "resume-gap",
                            code: ErrorCodes.ChangeStreamHistoryLost,
                            shardId: st.shard0.shardName,
                        },
                    },
                    {
                        operationType: "insert",
                        documentKey: {_id: "B"},
                        fullDocument: {_id: "B"},
                        ns: {db: db.getName(), coll: coll.getName()},
                    },
                    {
                        operationType: "insert",
                        documentKey: {_id: "C"},
                        fullDocument: {_id: "C"},
                        ns: {db: db.getName(), coll: coll.getName()},
                    },
                ],
                canonicalizeEvent,
            );
        });
    });
});

// The gap event only reports that everything before its boundary is lost: nothing at the boundary
// has been read, so the stream must resume exactly at it and deliver the events living from there
// on. The surviving ids, read off the oplog after the rollover, pin hole-freeness. The same
// contract holds for both reader versions: v2 retargets internally, v1 is restarted by the
// fixture like a driver would. The stream is opened without an explicit version, so each suite
// which runs this file exercises it with its own reader version.
describe("A change stream delivering the surviving events of a resume gap", function () {
    it("delivers every insert from the gap boundary on, without holes", function () {
        const st = new ShardingTest({
            shards: 1,
            mongos: 1,
            config: 1,
            configOptions: {
                oplogSize: 1,
                oplogMinRetentionHours: 0.000001,
                syncdelay: 1,
                setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
            },
            rs: {
                nodes: 1,
                oplogSize: 1,
                oplogMinRetentionHours: 0.000001,
                syncdelay: 1,
                // No periodic noops on the shard: the oplog must not roll over again while
                // the stream is collecting, or the cursor dies with CappedPositionLost.
            },
            other: {enableBalancer: false},
        });
        try {
            const db = st.s.getDB(jsTestName());
            const coll = db.test;
            assert.commandWorked(
                db.adminCommand({
                    enableSharding: db.getName(),
                    primaryShard: st.shard0.shardName,
                }),
            );

            withChangeStreamTest(db, (cst) => {
                const cursor = cst.startWatchingChanges({
                    pipeline: [{$changeStream: {showErrorsAsEvents: true}}],
                    collection: coll,
                });
                assert.commandWorked(coll.insert({_id: "A"}));
                cst.getNextChanges(cursor, 1, true);

                // Roll the shard's oplog with inserts to the watched collection. Batched
                // writes are recorded as applyOps entries on admin.$cmd, whose sub-inserts
                // share the entry's timestamp: the first such entry sits at the boundary.
                const primary = st.rs0.getPrimary();
                rollOplogAndFreeze(primary, coll);

                const collNs = coll.getFullName();
                const idsFromEntry = (entry) =>
                    entry.op === "i" && entry.ns === collNs
                        ? [entry.o._id]
                        : entry.op === "c"
                          ? (entry.o.applyOps ?? [])
                                .filter((a) => a.op === "i" && a.ns === collNs)
                                .map((a) => a.o._id)
                          : [];

                // All inserts on the watched collection surviving the rollover, in order.
                const survivingIds = primary
                    .getDB("local")
                    .oplog.rs.find()
                    .sort({$natural: 1})
                    .toArray()
                    .flatMap(idsFromEntry);
                assert.gt(survivingIds.length, 0, "Expected surviving inserts");

                // Also roll the config server's oplog: both reader versions keep a monitoring
                // cursor on the config server, whose rollover fails that cursor with a raw
                // 'CappedPositionLost'. With the opt-in, the failure is converted into a
                // resumable error, so the fixture reopens the stream and the surviving events
                // are still delivered.
                const configPrimary = st.configRS.getPrimary();
                rollOplogAndFreeze(
                    configPrimary,
                    configPrimary.getDB("configOplogRolloverFiller").filler,
                );

                assert.commandWorked(coll.insert({_id: "C"}));

                // The stream must deliver: the gap, then every surviving insert in order -
                // no hole at the boundary, none skipped. The sentinel is inserted after the
                // scan, so it is appended to the expected list explicitly.
                const seen = readUntil(cst, cursor, "C");
                assert.eq(
                    seen,
                    [
                        `error(ChangeStreamHistoryLost, shardId=${st.shard0.shardName})`,
                        ...survivingIds,
                        "C",
                    ],
                    "Expected the gap followed by every surviving insert, without holes",
                    {seen, survivingCount: survivingIds.length},
                );
            });
        } finally {
            st.stop();
        }
    });
});

// Once every shard's oplog has rolled over, the placement history cleaner drops the placement
// entries predating the earliest surviving oplog entry. A v2 stream resuming from a token from
// before the rollovers cannot consult the placement at its resume point anymore, so it must
// downgrade to v1, which reports the gap and still delivers the surviving events.
describe("A v2 change stream resuming after the placement history was cleaned up", function () {
    it("delivers the gap and the surviving events after downgrading to v1", function () {
        const st = new ShardingTest({
            shards: 1,
            mongos: 1,
            config: 1,
            configOptions: {
                setParameter: {
                    writePeriodicNoops: true,
                    periodicNoopIntervalSecs: 1,
                    // Run the cleaner every second and never skip a round for the entry
                    // threshold, so the test can wait it out.
                    placementHistoryCleanerJobIntervalSecs: 1,
                    placementHistoryCleanerMinEntries: 0,
                },
            },
            rs: {
                nodes: 1,
                oplogSize: 1,
                oplogMinRetentionHours: 0.000001,
                syncdelay: 1,
                setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
            },
            other: {enableBalancer: false},
        });
        try {
            const db = st.s.getDB(jsTestName());
            const coll = db.test;
            assert.commandWorked(
                db.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
            );

            const tokenEvent = withChangeStreamTest(db, (cst) => {
                const cursor = openStream(cst, coll, {version: "v2"});
                assert.commandWorked(coll.insert({_id: "A"}));
                return collectUntil(cst, cursor, () => true)[0];
            });

            // Roll the oplog over for each shard.
            const fillerColl = st.s.getDB(jsTestName() + "_filler").filler;
            rollOplogAndFreeze(st.rs0.getPrimary(), fillerColl);
            const earliestOplogTimestamp = getFirstOplogEntry(st.rs0.getPrimary(), {
                readConcern: "majority",
            }).ts;

            // Wait for the cleaner: it bumps the initialization marker's time to the earliest
            // surviving oplog entry, hiding the placement history predating the rollover. Each
            // namespace's most recent placement entry is always preserved.
            const configPrimary = st.configRS.getPrimary();
            assert.soon(() => {
                const marker = configPrimary.getDB("config").placementHistory.findOne({nss: ""});
                return marker && timestampCmp(marker.timestamp, earliestOplogTimestamp) >= 0;
            }, "Timed out waiting for the placement history cleanup");

            // Do the change stream stuff: resume from the pre-rollover token.
            assert.commandWorked(coll.insert({_id: "C"}));
            const seen = withChangeStreamTest(db, (cst) =>
                readUntil(
                    cst,
                    openStream(cst, coll, {version: "v2", resumeAfter: tokenEvent._id}),
                    "C",
                ),
            );
            jsTest.log.info("Observed events after placement history cleanup", {seen});
            assert.eq(
                seen,
                [`error(ChangeStreamHistoryLost, shardId=${st.shard0.shardName})`, "C"],
                "Expected the gap followed by the events after the rollover",
                {seen},
            );
        } finally {
            st.stop();
        }
    });
});

// A v2 stream opened before the watched database exists waits in the DbAbsent state, on a cursor
// over the config server. A rollover of the config server's oplog therefore surfaces as a resume
// gap while the stream waits, and the gap-driven retargeting re-derives the placement at the gap's
// boundary. Both outcomes of that re-derivation are exercised: nothing placed at the boundary
// keeps the stream DbAbsent, and a namespace created inside the gap makes it DbPresent. In either
// case the stream must stay alive and hole-free.
describe("A v2 change stream waiting in DbAbsent across a resume gap", function () {
    let st;

    before(function () {
        st = new ShardingTest({
            shards: 1,
            mongos: 1,
            config: 1,
            // A 1MB config server oplog: the DbAbsent stream waits on the config server, so this
            // is the oplog whose rollover produces the gap. The retention is high, so the
            // marker-based truncator does not cut the oplog down under the stream while the gap
            // is being delivered; 'rollConfigOplog' lowers it for the rollover only.
            configOptions: {oplogSize: 1, oplogMinRetentionHours: 24, syncdelay: 1},
            rs: {nodes: 1},
            other: {enableBalancer: false},
        });
    });

    after(function () {
        st.stop();
    });

    // Rolls over the config server's oplog, so every entry written before the call is lost.
    function rollConfigOplog() {
        const configPrimary = st.configRS.getPrimary();
        rollOplogAndFreeze(configPrimary, configPrimary.getDB("configOplogRolloverFiller").filler);
    }

    // The gap the config server reports, identified by its source and code: its timestamps depend
    // on the rollover, and the config server names no shard.
    function isResumeGap(event) {
        return (
            event.operationType === "error" &&
            event.error.source === "resume-gap" &&
            event.error.code === ErrorCodes.ChangeStreamHistoryLost
        );
    }

    it("v2 strict: stays DbAbsent when nothing was placed at the gap boundary", function () {
        const absentDb = st.s.getDB(jsTestName() + "_absent_stay");
        const coll = absentDb.test;
        const comment = "resume_gap_db_absent_stay";

        // The resume point predates the rollover: opening the stream reports the gap. The watched
        // database does not exist yet, so nothing is placed at the boundary either.
        const resumePoint = getLatestOp(st.configRS.getPrimary()).ts;
        rollConfigOplog();

        withChangeStreamTest(absentDb, (cst) => {
            const cursor = openStream(
                cst,
                coll,
                {version: "v2", ignoreRemovedShards: false, startAtOperationTime: resumePoint},
                comment,
            );

            // The rollover is reported as a gap, and with nothing placed before the boundary the
            // stream keeps waiting on the config server instead of crashing or retargeting.
            const [gap] = collectUntil(cst, cursor, isResumeGap);
            assert(isResumeGap(gap), "Expected the rollover reported as a resume gap", {gap});
            cst.assertNoChange(cursor);
            assertOpenCursors(st, [], /*expectedConfigCursor=*/ true, cursorCommentFilter(comment));

            // The stream is still alive: creating the database transitions it to DbPresent, and
            // the events after the gap are delivered.
            assert.commandWorked(
                absentDb.adminCommand({
                    enableSharding: absentDb.getName(),
                    primaryShard: st.shard0.shardName,
                }),
            );
            assert.commandWorked(coll.insert({_id: "sentinel"}));
            // The gap was already consumed above, so the sentinel is the only event left.
            const [insert] = collectUntil(
                cst,
                cursor,
                (event) => event.documentKey?._id === "sentinel",
            );
            assert.eq(insert.documentKey._id, "sentinel", {gap});
            assertOpenCursors(
                st,
                [st.shard0.shardName],
                /*expectedConfigCursor=*/ false,
                cursorCommentFilter(comment),
            );
        });
    });

    it("v2 strict: becomes DbPresent when the watched namespace was created inside the gap", function () {
        const absentDb = st.s.getDB(jsTestName() + "_absent_present");
        const coll = absentDb.test;
        const comment = "resume_gap_db_absent_present";

        // The resume point predates the database's creation, so opening the stream installs the
        // DbAbsent state from the placement as of it.
        const resumePoint = getLatestOp(st.configRS.getPrimary()).ts;
        assert.commandWorked(
            absentDb.adminCommand({
                enableSharding: absentDb.getName(),
                primaryShard: st.shard0.shardName,
            }),
        );
        assert.commandWorked(
            absentDb.runCommand({
                createUnsplittableCollection: coll.getName(),
                dataShard: st.shard0.shardName,
            }),
        );

        // The rollover hides the creation: the stream can only learn of the namespace through the
        // gap-driven retargeting, which re-derives the placement at the gap's boundary.
        rollConfigOplog();

        withChangeStreamTest(absentDb, (cst) => {
            const cursor = openStream(
                cst,
                coll,
                {
                    version: "v2",
                    ignoreRemovedShards: false,
                    startAtOperationTime: resumePoint,
                },
                comment,
            );
            assert.commandWorked(coll.insert({_id: "sentinel"}));

            const [gap, insert] = collectUntil(
                cst,
                cursor,
                (event) => event.documentKey?._id === "sentinel",
            );
            assert(isResumeGap(gap), "Expected the rollover reported as a resume gap", {gap});
            assert.eq(insert.documentKey._id, "sentinel", {gap});

            // The placement adopted at the boundary has the stream reading from the data shard.
            assertOpenCursors(
                st,
                [st.shard0.shardName],
                /*expectedConfigCursor=*/ false,
                cursorCommentFilter(comment),
            );
        });
    });
});
