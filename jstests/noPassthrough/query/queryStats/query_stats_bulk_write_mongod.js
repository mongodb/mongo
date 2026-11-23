/**
 * Tests that mongod records query stats for the individual update, delete and insert ops of a
 * bulkWrite command, keyed separately from the standalone write commands.
 *
 * @tags: [featureFlagQueryStatsAdditionalWriteCommands]
 */
import {after, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {getQueryStats, resetQueryStatsStore} from "jstests/libs/query/query_stats_utils.js";
import {
    describeWriteCmdQueryStatsReplicaSetTests,
    resetQueryStatsCollection,
    standaloneWriteCmdQueryStatsFixture,
} from "jstests/libs/query/query_stats_write_cmd_utils.js";

function getBulkWriteQueryStats(conn, collName, op) {
    const extraMatch = op ? {"key.queryShape.op": op} : {};
    return getQueryStats(conn, {collName, commandName: "bulkWrite", extraMatch});
}

function getStandaloneQueryStats(conn, collName, commandName) {
    return getQueryStats(conn, {collName, commandName});
}

function getSingleBulkWriteQueryStats(conn, collName, op) {
    const rows = getBulkWriteQueryStats(conn, collName, op);
    assert.eq(1, rows.length, `Expected one bulkWrite ${op} row`, {rows});
    return rows[0];
}

function assertWriteSums(entry, expected) {
    for (const [name, sum] of Object.entries(expected)) {
        assert.eq(entry.metrics.writes[name].sum, sum, `Unexpected ${name}`, {entry});
    }
}

function runBulkWrite(conn, collName, ops, extra = {}) {
    const res = assert.commandWorked(
        conn.adminCommand({bulkWrite: 1, ops, nsInfo: [{ns: `test.${collName}`}], ...extra}),
    );
    return res;
}

function runBulkWriteTests(ctxFn) {
    it("records one row per op type with the bulkWrite op shape", function () {
        const {conn, collName} = ctxFn();
        const res = runBulkWrite(conn, collName, [
            {update: 0, filter: {v: {$lte: 2}}, updateMods: {$set: {a: 1}}, multi: true},
            {delete: 0, filter: {v: 8}},
            {insert: 0, document: {_id: 1, v: 100}},
        ]);
        assert.eq(0, res.nErrors, res);

        const cmdNs = {db: "test", coll: collName};

        const update = getSingleBulkWriteQueryStats(conn, collName, "update");
        assert.eq(update.metrics.execCount, 1, update);
        assertWriteSums(update, {nMatched: 2, nModified: 2, nDeleted: 0, nInserted: 0});
        assert.docEq(
            {
                cmdNs,
                command: "bulkWrite",
                op: "update",
                filter: {v: {$lte: "?number"}},
                updateMods: {$set: {a: "?number"}},
                multi: true,
                upsert: false,
            },
            update.key.queryShape,
        );

        const del = getSingleBulkWriteQueryStats(conn, collName, "delete");
        assert.eq(del.metrics.execCount, 1, del);
        assertWriteSums(del, {nDeleted: 1, nMatched: 0, nInserted: 0});
        assert.docEq(
            {
                cmdNs,
                command: "bulkWrite",
                op: "delete",
                filter: {v: {$eq: "?number"}},
                multi: false,
            },
            del.key.queryShape,
        );

        const insert = getSingleBulkWriteQueryStats(conn, collName, "insert");
        assert.eq(insert.metrics.execCount, 1, insert);
        assertWriteSums(insert, {nInserted: 1, nMatched: 0, nDeleted: 0});
        assert.docEq(
            {cmdNs, command: "bulkWrite", op: "insert", documents: "?array<?object>"},
            insert.key.queryShape,
        );
    });

    // Like the standalone commands, simple _id ops that take the express path are still recorded.
    it("records update and delete ops with an _id filter", function () {
        const {conn, collName} = ctxFn();
        const res = runBulkWrite(conn, collName, [
            {update: 0, filter: {_id: 999}, updateMods: {$set: {a: 1}}},
            {delete: 0, filter: {_id: 998}},
        ]);
        assert.eq(0, res.nErrors, res);

        const update = getSingleBulkWriteQueryStats(conn, collName, "update");
        assertWriteSums(update, {nMatched: 1, nModified: 1});
        assert.docEq({_id: {$eq: "?number"}}, update.key.queryShape.filter, update);

        const del = getSingleBulkWriteQueryStats(conn, collName, "delete");
        assertWriteSums(del, {nDeleted: 1});
        assert.docEq({_id: {$eq: "?number"}}, del.key.queryShape.filter, del);
    });

    it("aggregates ops with the same shape into one row", function () {
        const {conn, collName} = ctxFn();
        runBulkWrite(conn, collName, [
            {update: 0, filter: {v: 1}, updateMods: {$set: {a: 1}}},
            {update: 0, filter: {v: 2}, updateMods: {$set: {a: 2}}},
        ]);
        const update = getSingleBulkWriteQueryStats(conn, collName, "update");
        assert.eq(update.metrics.execCount, 2, update);
        assertWriteSums(update, {nMatched: 2, nModified: 2});
    });

    it("does not share the query shape hash or key hash with standalone writes", function () {
        const {conn, testDB, collName} = ctxFn();
        runBulkWrite(conn, collName, [
            {update: 0, filter: {v: 1}, updateMods: {$set: {a: 1}}},
            {delete: 0, filter: {v: 2}},
            {insert: 0, document: {_id: 1, v: 100}},
        ]);
        assert.commandWorked(
            testDB.runCommand({update: collName, updates: [{q: {v: 3}, u: {$set: {a: 3}}}]}),
        );
        assert.commandWorked(
            testDB.runCommand({delete: collName, deletes: [{q: {v: 4}, limit: 1}]}),
        );
        assert.commandWorked(testDB.runCommand({insert: collName, documents: [{_id: 2, v: 200}]}));

        for (const command of ["update", "delete", "insert"]) {
            const bulk = getSingleBulkWriteQueryStats(conn, collName, command);
            const standalone = getStandaloneQueryStats(conn, collName, command);
            assert.eq(1, standalone.length, standalone);
            assert(!standalone[0].key.queryShape.hasOwnProperty("op"), standalone);
            assert.neq(bulk.queryShapeHash, standalone[0].queryShapeHash, {bulk, standalone});
            assert.neq(bulk.keyHash, standalone[0].keyHash, {bulk, standalone});
        }
    });

    // bulkWrite executes a run of adjacent inserts on the same namespace as one batch, so the run
    // is recorded as one execution. Any other op, or an insert on another namespace, ends the run.
    // Grouping only looks at adjacent ops, so it is the same for ordered and unordered bulkWrites.
    for (const ordered of [true, false]) {
        it(`records each adjacent insert run once (ordered: ${ordered})`, function () {
            const {conn, collName} = ctxFn();
            runBulkWrite(
                conn,
                collName,
                [
                    {insert: 0, document: {_id: 1}},
                    {insert: 0, document: {_id: 2}},
                    {update: 0, filter: {v: 1}, updateMods: {$set: {a: 1}}},
                    {insert: 0, document: {_id: 3}},
                ],
                {ordered},
            );
            const insert = getSingleBulkWriteQueryStats(conn, collName, "insert");
            assert.eq(insert.metrics.execCount, 2, insert);
            assertWriteSums(insert, {nInserted: 3});
        });
    }

    it("starts a new insert run when the namespace changes", function () {
        const {conn, testDB, collName} = ctxFn();
        const otherCollName = collName + "_other";
        testDB[otherCollName].drop();
        assert.commandWorked(
            conn.adminCommand({
                bulkWrite: 1,
                ops: [
                    {insert: 0, document: {_id: 1}},
                    {insert: 1, document: {_id: 1}},
                    {insert: 0, document: {_id: 2}},
                ],
                nsInfo: [{ns: `test.${collName}`}, {ns: `test.${otherCollName}`}],
            }),
        );
        const insert = getSingleBulkWriteQueryStats(conn, collName, "insert");
        assert.eq(insert.metrics.execCount, 2, insert);
        assertWriteSums(insert, {nInserted: 2});
        const otherInsert = getSingleBulkWriteQueryStats(conn, otherCollName, "insert");
        assert.eq(otherInsert.metrics.execCount, 1, otherInsert);
        assertWriteSums(otherInsert, {nInserted: 1});
    });

    // Op A succeeds, op B fails during execution, and op C has a shape of its own.
    const kPartialFailureOps = [
        {update: 0, filter: {v: 1}, updateMods: {$set: {a: 1}}},
        {update: 0, filter: {s: "str"}, updateMods: {$inc: {s: 1}}},
        {delete: 0, filter: {v: {$gt: 7}}},
    ];

    it("does not record failed ops or ops skipped after an ordered failure", function () {
        const {conn, coll, collName} = ctxFn();
        assert.commandWorked(coll.insert({_id: 1, s: "str"}));
        resetQueryStatsStore(conn, "1MB");

        const res = runBulkWrite(conn, collName, kPartialFailureOps, {ordered: true});
        assert.eq(1, res.nErrors, res);

        const updates = getBulkWriteQueryStats(conn, collName, "update");
        assert.eq(1, updates.length, updates);
        assert(updates[0].key.queryShape.filter.hasOwnProperty("v"), updates);
        assert.eq([], getBulkWriteQueryStats(conn, collName, "delete"));
    });

    it("records ops after a failure when unordered", function () {
        const {conn, coll, collName} = ctxFn();
        assert.commandWorked(coll.insert({_id: 1, s: "str"}));
        resetQueryStatsStore(conn, "1MB");

        const res = runBulkWrite(conn, collName, kPartialFailureOps, {ordered: false});
        assert.eq(1, res.nErrors, res);

        const updates = getBulkWriteQueryStats(conn, collName, "update");
        assert.eq(1, updates.length, updates);
        assert(updates[0].key.queryShape.filter.hasOwnProperty("v"), updates);
        const del = getSingleBulkWriteQueryStats(conn, collName, "delete");
        assertWriteSums(del, {nDeleted: 1});
    });

    it("keys errorsOnly and cursor.batchSize separately from the default", function () {
        const {conn, collName} = ctxFn();
        const op = {update: 0, filter: {v: 1}, updateMods: {$set: {a: 1}}};
        runBulkWrite(conn, collName, [op]);
        runBulkWrite(conn, collName, [op], {errorsOnly: true});
        runBulkWrite(conn, collName, [op], {cursor: {batchSize: 5}});

        const rows = getBulkWriteQueryStats(conn, collName, "update");
        assert.eq(3, rows.length, rows);
        assert.eq(1, rows.filter((r) => r.key.errorsOnly === true).length, rows);
        const withBatchSize = rows.filter((r) => r.key.cursor !== undefined);
        assert.eq(1, withBatchSize.length, rows);
        assert.eq({batchSize: "?number"}, withBatchSize[0].key.cursor, rows);
    });

    // TODO SERVER-137428 Expect findAndModify to be recorded.
    it("does not record findAndModify", function () {
        const {conn, testDB, collName} = ctxFn();
        assert.commandWorked(
            testDB.runCommand({findAndModify: collName, query: {v: 1}, update: {$set: {a: 1}}}),
        );
        assert.commandWorked(
            testDB.runCommand({findAndModify: collName, query: {v: 2}, remove: true}),
        );
        assert.eq([], getQueryStats(conn, {collName}));
    });

    // TODO SERVER-119643 Expect timeseries ops to be recorded.
    it("does not record ops on a timeseries collection", function () {
        const {conn, testDB} = ctxFn();
        const tsCollName = jsTestName() + "_ts";
        testDB[tsCollName].drop();
        assert.commandWorked(
            testDB.createCollection(tsCollName, {timeseries: {timeField: "t", metaField: "m"}}),
        );
        const res = runBulkWrite(conn, tsCollName, [
            {insert: 0, document: {t: ISODate("2021-05-18T00:00:00.000Z"), m: 1, v: 1}},
            {update: 0, filter: {m: 1}, updateMods: {$set: {m: 2}}, multi: true},
            {delete: 0, filter: {m: 2}, multi: true},
        ]);
        assert.eq(0, res.nErrors, res);
        assert.eq([], getBulkWriteQueryStats(conn, tsCollName));
    });
}

describe("bulkWrite query stats on a standalone mongod", function () {
    const collName = jsTestName() + "_standalone";
    const {setupFn, teardownFn} = standaloneWriteCmdQueryStatsFixture();
    let fixture, testDB, coll;

    before(function () {
        ({fixture, testDB} = setupFn());
        coll = testDB[collName];
    });

    after(function () {
        teardownFn(fixture);
    });

    beforeEach(function () {
        resetQueryStatsCollection(coll);
        resetQueryStatsStore(fixture, "1MB");
    });

    runBulkWriteTests(() => ({conn: fixture, testDB, coll, collName}));
});

describeWriteCmdQueryStatsReplicaSetTests(
    "bulkWrite query stats on a replica set",
    function (ctxFn) {
        runBulkWriteTests(ctxFn);

        it("does not re-record update and delete ops replayed by a retry", function () {
            const {conn, collName} = ctxFn();
            const ops = [
                {update: 0, filter: {v: 1}, updateMods: {$set: {a: 1}}},
                {delete: 0, filter: {v: 2}},
            ];
            const retryable = {lsid: {id: UUID()}, txnNumber: NumberLong(1)};
            runBulkWrite(conn, collName, ops, retryable);
            const retry = runBulkWrite(conn, collName, ops, retryable);
            assert.eq([0, 1], retry.retriedStmtIds, retry);

            for (const command of ["update", "delete"]) {
                const row = getSingleBulkWriteQueryStats(conn, collName, command);
                assert.eq(row.metrics.execCount, 1, row);
            }
        });

        it("counts a retried insert group the same way as a retried insert command", function () {
            const {conn, testDB, collName} = ctxFn();
            const execCount = (rows) => (rows.length ? rows[0].metrics.execCount : 0);

            const insertCmd = {
                insert: collName,
                documents: [{_id: 1}],
                lsid: {id: UUID()},
                txnNumber: NumberLong(1),
            };
            assert.commandWorked(testDB.runCommand(insertCmd));
            const standaloneFirst = execCount(getStandaloneQueryStats(conn, collName, "insert"));
            assert.commandWorked(testDB.runCommand(insertCmd));
            const standaloneRetryDelta =
                execCount(getStandaloneQueryStats(conn, collName, "insert")) - standaloneFirst;

            const ops = [{insert: 0, document: {_id: 2}}];
            const retryable = {lsid: {id: UUID()}, txnNumber: NumberLong(1)};
            runBulkWrite(conn, collName, ops, retryable);
            const bulkFirst = execCount(getBulkWriteQueryStats(conn, collName, "insert"));
            assert.eq(1, bulkFirst);
            runBulkWrite(conn, collName, ops, retryable);
            const bulkRetryDelta =
                execCount(getBulkWriteQueryStats(conn, collName, "insert")) - bulkFirst;

            assert.eq(standaloneRetryDelta, bulkRetryDelta);
        });
    },
);
