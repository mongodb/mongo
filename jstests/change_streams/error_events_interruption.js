/**
 * Tests that, on a stream opted in with 'showErrorsAsEvents', a getMore which is interrupted by
 * 'killCursors' or by the expiry of 'maxTimeMS' fails with the interruption, and is never turned
 * into an error event.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   requires_fcv_91,
 *   assumes_against_mongod_not_mongos,
 *   assumes_read_preference_unchanged,
 *   do_not_wrap_aggregations_in_facets,
 *   uses_change_streams,
 *   uses_parallel_shell,
 *   requires_replication,
 * ]
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {describe, it} from "jstests/libs/mochalite.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {
    kFailingUserStagePipelines,
    kErrorsAsEventsOptIn,
    setUpChangeStreamTest,
    skipTestIfErrorsAsEventsDisabled,
} from "jstests/libs/query/change_stream_util.js";

skipTestIfErrorsAsEventsDisabled(db);

const testDB = db.getSiblingDB(jsTestName());
const collName = "test";

describe("An interrupted getMore on an opted-in change stream", function () {
    const t = setUpChangeStreamTest(testDB, collName);

    it("fails with CursorKilled when the cursor is killed during the getMore", function () {
        // A suite may cap the time a getMore waits with 'operationResponseMaxMS', which leaves no
        // getMore to kill. An explicit value of 0 is left alone and keeps the getMore waiting.
        const cursor = t.cst.startWatchingChanges({
            pipeline: [
                {$changeStream: kErrorsAsEventsOptIn},
                ...kFailingUserStagePipelines.addFields,
            ],
            collection: t.coll,
            aggregateOptions: {
                cursor: {batchSize: 0},
                querySettings: {queryKnobs: {operationResponseMaxMS: 0}},
            },
        });

        // Kills the cursor once the getMore is waiting for events, as none is written. The cursor
        // id is passed as a string, as a NumberLong does not survive the trip to the thread.
        const killer = new Thread(
            (host, dbName, collName, cursorId) => {
                const conn = new Mongo(host);
                const id = NumberLong(cursorId);
                assert.soon(
                    () =>
                        conn
                            .getDB("admin")
                            .aggregate([{$currentOp: {}}, {$match: {"command.getMore": id}}])
                            .toArray().length > 0,
                    "Expected the getMore to be running",
                );
                return conn.getDB(dbName).runCommand({killCursors: collName, cursors: [id]});
            },
            testDB.getMongo().host,
            testDB.getName(),
            collName,
            cursor.id.toString().match(/\d+/)[0],
        );
        killer.start();
        const res = testDB.runCommand({
            getMore: cursor.id,
            collection: collName,
            maxTimeMS: 5 * 60 * 1000,
        });
        killer.join();
        assert.commandWorked(killer.returnData());
        assert.commandFailedWithCode(res, ErrorCodes.CursorKilled);
    });

    it("does not turn the expiry of maxTimeMS during the getMore into an error event", function () {
        const cursor = t.open(kFailingUserStagePipelines.addFields, kErrorsAsEventsOptIn);
        const failPoint = configureFailPoint(testDB, "maxTimeAlwaysTimeOut");
        try {
            const res = testDB.runCommand({
                getMore: cursor.id,
                collection: collName,
                maxTimeMS: 1000,
            });
            // The getMore of a change stream may return an empty batch when maxTimeMS expires, or
            // fail with the expiry, but it never returns an error event for it.
            if (res.ok) {
                assert.eq(res.cursor.nextBatch, [], res);
            } else {
                assert.commandFailedWithCode(res, ErrorCodes.MaxTimeMSExpired);
            }
        } finally {
            failPoint.off();
        }
    });
});
