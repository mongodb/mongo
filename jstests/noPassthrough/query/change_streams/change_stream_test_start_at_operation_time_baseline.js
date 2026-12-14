/**
 * Verifies that ChangeStreamTest checks the first token returned by a stream opened with
 * 'startAtOperationTime' against the requested timestamp.
 */
import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import {withChangeStreamTest} from "jstests/libs/query/change_stream_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

const dbName = "change_stream_start_at_operation_time_baseline";
let rst;
let db;

describe("ChangeStreamTest startAtOperationTime token baseline", function () {
    before(function () {
        rst = new ReplSetTest({nodes: 1});
        rst.startSet();
        rst.initiate();
        db = rst.getPrimary().getDB(dbName);
    });

    after(function () {
        if (rst) {
            rst.stopSet();
        }
    });

    afterEach(function () {
        assert.commandWorked(db.runCommand({dropDatabase: 1}));
    });

    const checkFirstToken = (injectEvent) => {
        withChangeStreamTest(db, (cst) => {
            const coll = db.getCollection("coll");
            // This token is positioned at the current cluster time, which is before the future
            // start time used below.
            const earlyCursor = cst.startWatchingChanges({
                pipeline: [{$changeStream: {}}],
                collection: coll,
                aggregateOptions: {cursor: {batchSize: 0}},
            });
            const earlyToken = earlyCursor.postBatchResumeToken;
            assert(earlyToken, "expected a postBatchResumeToken", {earlyCursor});

            const startTime = new Timestamp(Math.floor(Date.now() / 1000) + 3600, 1);
            assert.lt(
                timestampCmp(decodeResumeToken(earlyToken).clusterTime, startTime),
                0,
                "the early token should predate the requested start time",
            );

            const originalRunCommand = db.runCommand;
            db.runCommand = function (cmd) {
                const res = originalRunCommand.call(this, cmd);
                if (
                    cmd.aggregate &&
                    res.ok &&
                    res.cursor &&
                    cmd.pipeline?.[0]?.$changeStream?.startAtOperationTime
                ) {
                    if (injectEvent) {
                        res.cursor.firstBatch = [{_id: earlyToken, operationType: "insert"}];
                    } else {
                        res.cursor.postBatchResumeToken = earlyToken;
                    }
                }
                return res;
            };

            try {
                const error = assert.throws(() =>
                    cst.startWatchingChanges({
                        pipeline: [{$changeStream: {startAtOperationTime: startTime}}],
                        collection: coll,
                        aggregateOptions: {cursor: {batchSize: 0}},
                    }),
                );
                assert(
                    error.message.includes("First resume token is before startAtOperationTime"),
                    "expected a startAtOperationTime regression error",
                    {error, earlyToken, startTime, injectEvent},
                );
            } finally {
                db.runCommand = originalRunCommand;
            }
        });
    };

    it("rejects a first postBatchResumeToken before the requested time", function () {
        checkFirstToken(false);
    });

    it("rejects a first event token before the requested time", function () {
        checkFirstToken(true);
    });
});
