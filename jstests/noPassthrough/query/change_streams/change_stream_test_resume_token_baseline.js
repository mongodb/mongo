/**
 * Verifies that ChangeStreamTest checks returned resume tokens against the last token observed on
 * a stream, not against the fixed resumeAfter/startAfter token it was opened with.
 */
import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import {withChangeStreamTest} from "jstests/libs/query/change_stream_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

const dbName = "change_stream_resume_token_baseline";
let rst;
let db;

describe("ChangeStreamTest resume token regression baseline", function () {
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

    const checkBaseline = (resumeOption) => {
        withChangeStreamTest(db, (cst) => {
            const coll = db.getCollection("coll");
            const openingCursor = cst.startWatchingChanges({
                pipeline: [{$changeStream: {}}],
                collection: coll,
                aggregateOptions: {cursor: {batchSize: 0}},
            });
            assert.commandWorked(coll.insert({_id: 1}));
            const tokenA = cst.getNextChange(openingCursor)._id;

            const changeStreamOptions = {};
            changeStreamOptions[resumeOption] = tokenA;
            const cursor = cst.startWatchingChanges({
                pipeline: [{$changeStream: changeStreamOptions}],
                collection: coll,
            });
            assert.commandWorked(coll.insert({_id: 2}));
            assert.eq("insert", cst.getNextChange(cursor).operationType);

            // The resumed stream has advanced past tokenA. Returning tokenA again is a
            // regression even though it equals the token the stream was opened with.
            const originalRunCommand = db.runCommand;
            db.runCommand = function (cmd) {
                const res = originalRunCommand.call(this, cmd);
                if (cmd.getMore && res.ok && res.cursor) {
                    res.cursor.postBatchResumeToken = tokenA;
                }
                return res;
            };

            try {
                const error = assert.throws(() => cst.getNextBatch(cursor));
                assert(
                    error.message.includes("postBatchResumeToken regressed"),
                    "expected a postBatchResumeToken regression error",
                    {error, resumeOption, tokenA},
                );
            } finally {
                db.runCommand = originalRunCommand;
            }
        });
    };

    it("uses the last observed token on streams opened with resumeAfter", function () {
        checkBaseline("resumeAfter");
    });

    it("uses the last observed token on streams opened with startAfter", function () {
        checkBaseline("startAfter");
    });
});
