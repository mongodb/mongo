/**
 * Tests that mongod records query stats for the individual update, delete and insert ops of a
 * bulkWrite command, keyed separately from the standalone write commands.
 *
 * @tags: [featureFlagQueryStatsAdditionalWriteCommands]
 */
import {after, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    assertAggregatedMetric,
    getCursorMetrics,
    getQueryStats,
    resetQueryStatsStore,
} from "jstests/libs/query/query_stats_utils.js";
import {
    describeWriteCmdQueryStatsReplicaSetTests,
    resetQueryStatsCollection,
    standaloneWriteCmdQueryStatsFixture,
} from "jstests/libs/query/query_stats_write_cmd_utils.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {
    assertNoErrorRecorded,
    queryStatsOptions,
} from "jstests/noPassthrough/query/queryStats/query_stats_for_errors/utils.js";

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

// Runs one insert run whose middle insert duplicates a seeded _id; an ordered bulkWrite skips the
// last insert. Returns the insert row.
function runInsertsWithOneDuplicate(conn, collName, ordered) {
    const res = runBulkWrite(
        conn,
        collName,
        [
            {insert: 0, document: {_id: 1}},
            {insert: 0, document: {_id: 999}},
            {insert: 0, document: {_id: 2}},
        ],
        {ordered},
    );
    assert.eq(1, res.nErrors, res);
    const nInserted = ordered ? 1 : 2;
    assert.eq(nInserted, res.nInserted, res);

    const insert = getSingleBulkWriteQueryStats(conn, collName, "insert");
    assert.eq(insert.metrics.execCount, 1, insert);
    assertAggregatedMetric(insert.metrics.writes, "nInserted", {
        sum: nInserted,
        min: nInserted,
        max: nInserted,
        sumOfSq: nInserted ** 2,
    });
    // The failed insert still counts as an op the client wrote in the group.
    assertAggregatedMetric(insert.metrics.writes, "nInsertOps", {
        sum: 3,
        min: 3,
        max: 3,
        sumOfSq: 9,
    });
    return insert;
}

// Runs one insert run where every insert duplicates a seeded _id; an ordered bulkWrite skips the
// second insert. Returns the insert row.
function runDuplicateInserts(conn, collName, ordered) {
    const res = runBulkWrite(
        conn,
        collName,
        [
            {insert: 0, document: {_id: 999}},
            {insert: 0, document: {_id: 998}},
        ],
        {ordered},
    );
    assert.eq(ordered ? 1 : 2, res.nErrors, res);
    assert.eq(0, res.nInserted, res);

    const insert = getSingleBulkWriteQueryStats(conn, collName, "insert");
    assert.eq(insert.metrics.execCount, 1, insert);
    assertAggregatedMetric(insert.metrics.writes, "nInserted", {
        sum: 0,
        min: 0,
        max: 0,
        sumOfSq: 0,
    });
    assertAggregatedMetric(insert.metrics.writes, "nInsertOps", {
        sum: 2,
        min: 2,
        max: 2,
        sumOfSq: 4,
    });
    return insert;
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
        assertAggregatedMetric(update.metrics.writes, "nInsertOps", {
            sum: 0,
            min: 0,
            max: 0,
            sumOfSq: 0,
        });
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
        assertAggregatedMetric(del.metrics.writes, "nInsertOps", {
            sum: 0,
            min: 0,
            max: 0,
            sumOfSq: 0,
        });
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

    // The group is timed as a whole, so its execution time is recorded once.
    it("records an adjacent insert run as one execution", function () {
        const {conn, collName} = ctxFn();
        runBulkWrite(conn, collName, [
            {insert: 0, document: {_id: 1}},
            {insert: 0, document: {_id: 2}},
            {insert: 0, document: {_id: 3}},
        ]);
        const insert = getSingleBulkWriteQueryStats(conn, collName, "insert");
        assert.eq(insert.metrics.execCount, 1, insert);
        assertAggregatedMetric(insert.metrics.writes, "nInserted", {
            sum: 3,
            min: 3,
            max: 3,
            sumOfSq: 9,
        });
        assertAggregatedMetric(insert.metrics.writes, "nInsertOps", {
            sum: 3,
            min: 3,
            max: 3,
            sumOfSq: 9,
        });

        const {totalExecMicros, lastExecutionMicros} = insert.metrics;
        const groupMicros = Number(totalExecMicros.sum);
        assert.eq(groupMicros, totalExecMicros.min, "Expected one timing sample", {insert});
        assert.eq(groupMicros, totalExecMicros.max, "Expected one timing sample", {insert});
        assert.eq(groupMicros, lastExecutionMicros, "Unexpected last execution time", {insert});
        assert.docEq(totalExecMicros, getCursorMetrics(insert.metrics).firstResponseExecMicros);
    });

    // With the storage batch size lowered, one group runs as several batches under one CurOp.
    it("records a group that spans multiple storage batches as one execution", function () {
        const {conn, collName} = ctxFn();
        const original = assert.commandWorked(
            conn.adminCommand({getParameter: 1, internalInsertMaxBatchSize: 1}),
        ).internalInsertMaxBatchSize;
        try {
            assert.commandWorked(
                conn.adminCommand({setParameter: 1, internalInsertMaxBatchSize: 2}),
            );
            runBulkWrite(conn, collName, [
                {insert: 0, document: {_id: 1}},
                {insert: 0, document: {_id: 2}},
                {insert: 0, document: {_id: 3}},
                {insert: 0, document: {_id: 4}},
                {insert: 0, document: {_id: 5}},
            ]);
        } finally {
            assert.commandWorked(
                conn.adminCommand({setParameter: 1, internalInsertMaxBatchSize: original}),
            );
        }

        const insert = getSingleBulkWriteQueryStats(conn, collName, "insert");
        assert.eq(insert.metrics.execCount, 1, insert);
        assertAggregatedMetric(insert.metrics.writes, "nInserted", {
            sum: 5,
            min: 5,
            max: 5,
            sumOfSq: 25,
        });
        assertAggregatedMetric(insert.metrics.writes, "nInsertOps", {
            sum: 5,
            min: 5,
            max: 5,
            sumOfSq: 25,
        });
    });

    // Any other op ends an insert run; grouping only looks at adjacent ops, so ordered and
    // unordered bulkWrites are the same.
    const kRunEndingOps = {
        update: {update: 0, filter: {v: 1}, updateMods: {$set: {a: 1}}},
        delete: {delete: 0, filter: {v: 8}},
    };
    for (const [opName, runEndingOp] of Object.entries(kRunEndingOps)) {
        for (const ordered of [true, false]) {
            it(`records each run of inserts split by ${opName} (ordered: ${ordered})`, function () {
                const {conn, collName} = ctxFn();
                runBulkWrite(
                    conn,
                    collName,
                    [
                        {insert: 0, document: {_id: 1}},
                        {insert: 0, document: {_id: 2}},
                        runEndingOp,
                        {insert: 0, document: {_id: 3}},
                    ],
                    {ordered},
                );
                const insert = getSingleBulkWriteQueryStats(conn, collName, "insert");
                assert.eq(insert.metrics.execCount, 2, insert);
                assertAggregatedMetric(insert.metrics.writes, "nInserted", {
                    sum: 3,
                    min: 1,
                    max: 2,
                    sumOfSq: 5,
                });
                assertAggregatedMetric(insert.metrics.writes, "nInsertOps", {
                    sum: 3,
                    min: 1,
                    max: 2,
                    sumOfSq: 5,
                });
            });
        }
    }

    it("records the runs of each namespace in their own row", function () {
        const {conn, testDB, collName} = ctxFn();
        const otherCollName = collName + "_other";
        testDB[otherCollName].drop();
        try {
            assert.commandWorked(
                conn.adminCommand({
                    bulkWrite: 1,
                    ops: [
                        {insert: 0, document: {_id: 1}},
                        {insert: 0, document: {_id: 2}},
                        {insert: 1, document: {_id: 1}},
                        {insert: 1, document: {_id: 2}},
                        {insert: 0, document: {_id: 3}},
                    ],
                    nsInfo: [{ns: `test.${collName}`}, {ns: `test.${otherCollName}`}],
                }),
            );
            const insert = getSingleBulkWriteQueryStats(conn, collName, "insert");
            assert.eq(insert.metrics.execCount, 2, insert);
            assertAggregatedMetric(insert.metrics.writes, "nInserted", {
                sum: 3,
                min: 1,
                max: 2,
                sumOfSq: 5,
            });
            assertAggregatedMetric(insert.metrics.writes, "nInsertOps", {
                sum: 3,
                min: 1,
                max: 2,
                sumOfSq: 5,
            });
            const otherInsert = getSingleBulkWriteQueryStats(conn, otherCollName, "insert");
            assert.eq(otherInsert.metrics.execCount, 1, otherInsert);
            assertAggregatedMetric(otherInsert.metrics.writes, "nInserted", {
                sum: 2,
                min: 2,
                max: 2,
                sumOfSq: 4,
            });
            assertAggregatedMetric(otherInsert.metrics.writes, "nInsertOps", {
                sum: 2,
                min: 2,
                max: 2,
                sumOfSq: 4,
            });
        } finally {
            testDB[otherCollName].drop();
        }
    });

    for (const ordered of [true, false]) {
        it(`records a run with failed inserts as one execution (ordered: ${ordered})`, function () {
            const {conn, collName} = ctxFn();
            runInsertsWithOneDuplicate(conn, collName, ordered);
        });

        it(`records a run where every insert fails without inserting (ordered: ${ordered})`, function () {
            const {conn, collName} = ctxFn();
            runDuplicateInserts(conn, collName, ordered);
        });

        it(`counts only the inserts that pass document validation (ordered: ${ordered})`, function () {
            const {conn, testDB, collName} = ctxFn();
            const validatedCollName = collName + "_validated";
            testDB[validatedCollName].drop();
            assert.commandWorked(
                testDB.createCollection(validatedCollName, {validator: {a: {$exists: true}}}),
            );
            try {
                // An ordered bulkWrite skips the last insert after the invalid one fails.
                const res = runBulkWrite(
                    conn,
                    validatedCollName,
                    [
                        {insert: 0, document: {_id: 1, a: 1}},
                        {insert: 0, document: {_id: 2}},
                        {insert: 0, document: {_id: 3, a: 1}},
                    ],
                    {ordered},
                );
                assert.eq(1, res.nErrors, res);
                assert.eq(ErrorCodes.DocumentValidationFailure, res.cursor.firstBatch[1].code, res);
                const nInserted = ordered ? 1 : 2;
                assert.eq(nInserted, res.nInserted, res);

                const insert = getSingleBulkWriteQueryStats(conn, validatedCollName, "insert");
                assert.eq(insert.metrics.execCount, 1, insert);
                assertAggregatedMetric(insert.metrics.writes, "nInserted", {
                    sum: nInserted,
                    min: nInserted,
                    max: nInserted,
                    sumOfSq: nInserted ** 2,
                });
                assertAggregatedMetric(insert.metrics.writes, "nInsertOps", {
                    sum: 3,
                    min: 3,
                    max: 3,
                    sumOfSq: 9,
                });
            } finally {
                testDB[validatedCollName].drop();
            }
        });
    }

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
    // Error collection is off here and on in the last describe block, so failing insert runs are
    // covered in both states.
    const {setupFn, teardownFn} = standaloneWriteCmdQueryStatsFixture({
        featureFlagQueryStatsErrors: false,
    });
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

        // A replayed insert group still records one execution, inserting nothing; replayed update
        // and delete ops are not re-recorded.
        it("records a replayed insert group as one execution that inserts nothing", function () {
            const {conn, collName} = ctxFn();
            const ops = [
                {insert: 0, document: {_id: 1}},
                {update: 0, filter: {v: 1}, updateMods: {$set: {a: 1}}},
                {delete: 0, filter: {v: 2}},
            ];
            const retryable = {lsid: {id: UUID()}, txnNumber: NumberLong(1)};
            runBulkWrite(conn, collName, ops, retryable);
            const retry = runBulkWrite(conn, collName, ops, retryable);
            assert.eq([0, 1, 2], retry.retriedStmtIds, retry);

            const insert = getSingleBulkWriteQueryStats(conn, collName, "insert");
            assert.eq(insert.metrics.execCount, 2, insert);
            assertAggregatedMetric(insert.metrics.writes, "nInserted", {
                sum: 1,
                min: 0,
                max: 1,
                sumOfSq: 1,
            });
            assertAggregatedMetric(insert.metrics.writes, "nInsertOps", {
                sum: 2,
                min: 1,
                max: 1,
                sumOfSq: 2,
            });

            for (const command of ["update", "delete"]) {
                const row = getSingleBulkWriteQueryStats(conn, collName, command);
                assert.eq(row.metrics.execCount, 1, row);
            }
        });

        // The retry's group counts the replayed inserts among the ops the client wrote in it.
        it("counts a retry's replayed inserts in nInsertOps", function () {
            const {conn, collName} = ctxFn();
            const ops = [
                {insert: 0, document: {_id: 1}},
                {insert: 0, document: {_id: 2}},
            ];
            const retryable = {lsid: {id: UUID()}, txnNumber: NumberLong(1)};
            runBulkWrite(conn, collName, ops, retryable);
            let insert = getSingleBulkWriteQueryStats(conn, collName, "insert");
            assert.eq(insert.metrics.execCount, 1, insert);
            assertAggregatedMetric(insert.metrics.writes, "nInserted", {
                sum: 2,
                min: 2,
                max: 2,
                sumOfSq: 4,
            });
            assertAggregatedMetric(insert.metrics.writes, "nInsertOps", {
                sum: 2,
                min: 2,
                max: 2,
                sumOfSq: 4,
            });

            // The retry replays stmtIds 0 and 1 and runs stmtId 2 for the first time.
            const retryOps = [...ops, {insert: 0, document: {_id: 3}}];
            const retry = runBulkWrite(conn, collName, retryOps, retryable);
            assert.eq([0, 1], retry.retriedStmtIds, retry);

            insert = getSingleBulkWriteQueryStats(conn, collName, "insert");
            assert.eq(insert.metrics.execCount, 2, insert);
            assertAggregatedMetric(insert.metrics.writes, "nInserted", {
                sum: 3,
                min: 1,
                max: 2,
                sumOfSq: 5,
            });
            assertAggregatedMetric(insert.metrics.writes, "nInsertOps", {
                sum: 5,
                min: 2,
                max: 3,
                sumOfSq: 13,
            });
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

// Covers the failing insert runs with error collection on; the standalone tests above pin it off.
describe("bulkWrite query stats with error collection on a replica set", function () {
    const collName = jsTestName() + "_errors";
    let rst, conn, coll;

    before(function () {
        rst = new ReplSetTest({nodes: 1, nodeOptions: queryStatsOptions({readSampleRate: 0})});
        rst.startSet();
        rst.initiate();
        conn = rst.getPrimary();
        coll = conn.getDB("test")[collName];
    });

    after(function () {
        rst?.stopSet();
    });

    beforeEach(function () {
        // resetQueryStatsCollection must run first: its insert creates an extra query stats entry.
        resetQueryStatsCollection(coll);
        resetQueryStatsStore(conn, "1MB");
    });

    for (const ordered of [true, false]) {
        it(`does not record the error of a failed insert (ordered: ${ordered})`, function () {
            const insert = runInsertsWithOneDuplicate(conn, collName, ordered);
            assertNoErrorRecorded(insert.metrics, "bulkWrite insert");
        });

        it(`records no error for a run where every insert fails (ordered: ${ordered})`, function () {
            const insert = runDuplicateInserts(conn, collName, ordered);
            assertNoErrorRecorded(insert.metrics, "bulkWrite insert");
        });
    }
});
