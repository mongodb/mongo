/**
 * Verifies that ChangeStreamTest validates the final batch of a closing getMore against the
 * preceding token of the same stream, and that independent streams keep their final resume tokens
 * separate after the server closes them. The server replaces the cursor id with 0 on the closing
 * reply, which must not make the validation fall back to a fresh state shared by all streams.
 */
import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import {withChangeStreamTest} from "jstests/libs/query/change_stream_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

const dbName = "change_stream_closed_cursor_validation";
let rst;
let db;

describe("ChangeStreamTest validation of a closing getMore batch", function () {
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

    it("validates the final batch against the preceding token of the same stream", function () {
        withChangeStreamTest(db, (cst) => {
            const coll = db.getCollection("coll");
            const cursor = cst.startWatchingChanges({
                pipeline: [{$changeStream: {}}],
                collection: coll,
                aggregateOptions: {cursor: {batchSize: 0}},
            });
            assert(cursor.postBatchResumeToken, "expected an initial postBatchResumeToken", {
                cursor,
            });
            // This token precedes every event the stream can observe, so exposing it as the
            // postBatchResumeToken of the final batch must be detected as a regression.
            const initialPbrt = cursor.postBatchResumeToken;

            assert.commandWorked(coll.insert({_id: 1}));
            assert.eq("insert", cst.getNextChange(cursor).operationType);

            const originalRunCommand = db.runCommand;
            let injections = 0;
            db.runCommand = function (cmd) {
                const res = originalRunCommand.call(this, cmd);
                if (cmd.getMore && res.ok && res.cursor && res.cursor.id == 0) {
                    ++injections;
                    res.cursor.postBatchResumeToken = initialPbrt;
                }
                return res;
            };

            try {
                assert.commandWorked(db.runCommand({drop: coll.getName()}));
                const error = assert.throws(() => {
                    assert.soon(() => {
                        cst.getNextChange(cursor, {blocking: false});
                        return cursor.id == 0;
                    });
                });
                assert(
                    error.message.includes("postBatchResumeToken regressed"),
                    "expected a postBatchResumeToken regression error",
                    {error, injections},
                );
                assert.gte(injections, 1, "no closing getMore was observed", {injections});
            } finally {
                db.runCommand = originalRunCommand;
            }
        });
    });

    it("keeps the final token of independently closed streams separate", function () {
        withChangeStreamTest(db, (cst) => {
            const openDrainAndClose = (collName) => {
                const coll = db.getCollection(collName);
                const cursor = cst.startWatchingChanges({
                    pipeline: [{$changeStream: {}}],
                    collection: coll,
                });
                assert.commandWorked(coll.insert({_id: 1}));
                assert.eq("insert", cst.getNextChange(cursor).operationType);
                assert.commandWorked(db.runCommand({drop: coll.getName()}));
                assert.soon(() => {
                    cst.getNextChange(cursor, {blocking: false});
                    return cursor.id == 0;
                });
                return cursor;
            };

            const cursorA = openDrainAndClose("collA");
            const tokenA = cst.getResumeToken(cursorA);
            const cursorB = openDrainAndClose("collB");
            const tokenB = cst.getResumeToken(cursorB);

            assert.neq(
                0,
                bsonWoCompare(tokenA, tokenB),
                "the two streams should have distinct final tokens",
                {tokenA, tokenB},
            );
            const tokenAAfter = cst.getResumeToken(cursorA);
            assert.eq(
                0,
                bsonWoCompare(tokenA, tokenAAfter),
                "closing another stream changed the first stream's final token",
                {tokenA, tokenAAfter, tokenB},
            );
        });
    });
});
