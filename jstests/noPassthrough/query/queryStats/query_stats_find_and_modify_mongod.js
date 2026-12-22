/**
 * Tests query stats for the findAndModify command on mongod.
 *
 * Covers that each findAndModify shape is recorded under its own command (separately from the
 * standalone update and delete commands), and that computing the shape does not consume the
 * execution context's memory-intensive expression budget.
 *
 * @tags: [featureFlagQueryStatsAdditionalWriteCommands]
 */
import {after, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {runWithKnobs} from "jstests/libs/query/knob_utils.js";
import {
    getQueryExecMetrics,
    getQueryStats,
    resetQueryStatsStore,
} from "jstests/libs/query/query_stats_utils.js";
import {
    describeWriteCmdQueryStatsReplicaSetTests,
    resetQueryStatsCollection,
    standaloneWriteCmdQueryStatsFixture,
} from "jstests/libs/query/query_stats_write_cmd_utils.js";

const kMemoryIntensiveLimitParam = "internalQueryMaxMemoryIntensiveExpressions";
const kProjection = {y: {$map: {input: "$x", in: "$$this"}}};
const kExpectedShapeProjection = {y: {$map: {input: "$x", as: "this", in: "$$this"}}, _id: true};

function getFindAndModifyQueryStats(conn, collName) {
    return getQueryStats(conn, {collName, commandName: "findAndModify"});
}

const kMetricTestCases = [
    {
        name: "update",
        command: {query: {_id: 1000}, update: {$set: {y: 1}}, new: true},
        returned: 1,
        writes: {nMatched: 1, nModified: 1, nUpdateOps: 1, nDeleteOps: 0},
    },
    {
        name: "update no match",
        command: {query: {_id: 1001}, update: {$set: {y: 1}}},
        returned: 0,
        writes: {nMatched: 0, nModified: 0, nUpdateOps: 1, nDeleteOps: 0},
    },
    {
        name: "upsert",
        command: {query: {_id: 1001}, update: {$set: {y: 1}}, upsert: true, new: true},
        returned: 1,
        writes: {nUpserted: 1, nInserted: 0, nUpdateOps: 1, nDeleteOps: 0},
    },
    {
        name: "upsert with new false",
        command: {query: {_id: 1001}, update: {$set: {y: 1}}, upsert: true, new: false},
        returned: 0,
        writes: {nUpserted: 1, nInserted: 0, nUpdateOps: 1, nDeleteOps: 0},
    },
    {
        name: "remove",
        command: {query: {_id: 1000}, remove: true},
        returned: 1,
        writes: {nDeleted: 1, nUpdateOps: 0, nDeleteOps: 1},
    },
    {
        name: "remove no match",
        command: {query: {_id: 1001}, remove: true},
        returned: 0,
        writes: {nDeleted: 0, nUpdateOps: 0, nDeleteOps: 1},
    },
];

function assertFindAndModifyMetrics(testCase, ctxFn) {
    const {conn, testDB, coll, collName} = ctxFn();
    assert.commandWorked(coll.insertOne({_id: 1000, y: 0}));
    const result = assert.commandWorked(
        testDB.runCommand({findAndModify: collName, ...testCase.command}),
    );
    assert.eq(testCase.returned, result.value === null ? 0 : 1, {result});
    const entries = getFindAndModifyQueryStats(conn, collName);
    assert.eq(1, entries.length, {entries});
    const metrics = entries[0].metrics;
    assert.eq(1, metrics.execCount, {metrics});
    assert.eq(testCase.returned, getQueryExecMetrics(metrics).docsReturned.sum, {metrics});
    for (const [name, expected] of Object.entries(testCase.writes)) {
        assert.eq(expected, metrics.writes[name].sum, {metrics, name});
    }
}

function runFindAndModifyTests(ctxFn) {
    it("reports the findAndModify shape hash in explain without recording stats", function () {
        const {conn, testDB, coll, collName} = ctxFn();
        for (const command of [
            {query: {y: 0}, update: {$set: {y: 1}}, fields: kProjection},
            {query: {y: 0}, remove: true, fields: kProjection},
        ]) {
            const request = {findAndModify: collName, ...command};
            const explain = assert.commandWorked(testDB.runCommand({explain: request}));
            assert(explain.queryShapeHash, "Expected a query shape hash", {explain});
            assert.eq(0, getFindAndModifyQueryStats(conn, collName).length);
            assert.commandWorked(testDB.runCommand(request));
            const entries = getFindAndModifyQueryStats(conn, collName);
            assert.eq(1, entries.length, {entries});
            assert.eq(entries[0].queryShapeHash, explain.queryShapeHash, {entries, explain});
            resetQueryStatsStore(conn, "1MB");
        }
    });

    // Replacing the let's literals with representative values makes it unfoldable ({$subtract:
    // [3, 2]} becomes {$subtract: [1, 1]}, so the enclosing $divide would divide by zero).
    // Computing the shape hash must not fold it, otherwise both explain and the write fail with
    // "can't $divide by zero" -- and serializing the store key must not evaluate it either,
    // otherwise the write would succeed but produce no $queryStats entry.
    it("handles a let that is unfoldable in representative form", function () {
        const {conn, testDB, collName} = ctxFn();
        const command = {
            findAndModify: collName,
            query: {y: 0},
            update: {$set: {y: 1}},
            let: {x: {$divide: [4, {$subtract: [3, 2]}]}},
            fields: kProjection,
        };
        const explain = assert.commandWorked(testDB.runCommand({explain: command}));
        assert(explain.queryShapeHash, "Expected a query shape hash", {explain});
        assert.eq(0, getFindAndModifyQueryStats(conn, collName).length);
        assert.commandWorked(testDB.runCommand(command));
        // The entry is recorded, and its hash matches the one explain reported.
        const entries = getFindAndModifyQueryStats(conn, collName);
        assert.eq(1, entries.length, {entries});
        assert.eq(explain.queryShapeHash, entries[0].queryShapeHash, {entries, explain});
    });

    it("records a shape when the query references an unfoldable let", function () {
        const {conn, testDB, coll, collName} = ctxFn();
        assert.commandWorked(coll.insertOne({_id: 1003, y: 0}));

        assert.commandWorked(
            testDB.runCommand({
                findAndModify: collName,
                query: {$expr: {$lt: ["$y", "$$x"]}},
                update: {$set: {y: 1}},
                let: {x: {$divide: [4, {$subtract: [3, 2]}]}},
            }),
        );

        const entries = getFindAndModifyQueryStats(conn, collName);
        assert.eq(1, entries.length, {entries});
        assert.eq({$expr: {$lt: ["$y", "$$x"]}}, entries[0].key.queryShape.query, {entries});
    });

    it("does not report a shape hash for the _id fast path in explain", function () {
        const {conn, testDB, collName} = ctxFn();
        for (const command of [
            {query: {_id: 1000}, update: {$set: {y: 1}}},
            {query: {_id: 1000}, remove: true},
        ]) {
            const explain = assert.commandWorked(
                testDB.runCommand({explain: {findAndModify: collName, ...command}}),
            );
            assert(!explain.hasOwnProperty("queryShapeHash"), {explain});
        }
        assert.eq(0, getFindAndModifyQueryStats(conn, collName).length);
    });

    it("aggregates operation counts across executions of the same shape", function () {
        const {conn, testDB, coll, collName} = ctxFn();
        assert.commandWorked(coll.insertMany([{_id: 1000}, {_id: 1001}]));
        for (const id of [1000, 1001]) {
            assert.commandWorked(
                testDB.runCommand({
                    findAndModify: collName,
                    query: {_id: id},
                    update: {$set: {y: 1}},
                    new: true,
                }),
            );
        }
        const entries = getFindAndModifyQueryStats(conn, collName);
        assert.eq(1, entries.length, {entries});
        assert.eq(2, entries[0].metrics.execCount, {entries});
        assert.eq(2, entries[0].metrics.writes.nUpdateOps.sum, {entries});
        assert.eq(2, getQueryExecMetrics(entries[0].metrics).docsReturned.sum, {entries});
    });

    for (const testCase of kMetricTestCases) {
        it(`records metrics for ${testCase.name}`, function () {
            assertFindAndModifyMetrics(testCase, ctxFn);
        });
    }

    it("records a shape for the update and the remove branches", function () {
        const {conn, testDB, coll, collName} = ctxFn();
        assert.commandWorked(coll.insertOne({_id: 1000, x: [1, 2], y: 0}));

        assert.commandWorked(
            testDB.runCommand({
                findAndModify: collName,
                query: {_id: 1000},
                update: [{$set: {y: 1}}],
                fields: kProjection,
                new: true,
            }),
        );
        assert.commandWorked(
            testDB.runCommand({
                findAndModify: collName,
                query: {x: [1, 2]},
                remove: true,
                fields: kProjection,
            }),
        );

        // One entry for the update shape and one for the remove shape, both recorded under
        // findAndModify rather than as a standalone update or delete.
        const entries = getFindAndModifyQueryStats(conn, collName);
        assert.eq(2, entries.length, () => entries);
        for (const entry of entries) {
            assert.eq("findAndModify", entry.key.queryShape.command, {entry});
            assert.eq(kExpectedShapeProjection, entry.key.queryShape.fields, {entry});
        }
    });

    it("does not consume the memory-intensive expression budget", function () {
        const {testDB, coll, collName} = ctxFn();
        assert.commandWorked(coll.insertOne({_id: 1001, x: [1, 2], y: 0}));

        runWithKnobs(
            testDB,
            () => {
                // The executor parses the projection again on the same context, so charging the
                // shape parse there too would count one memory-intensive expression twice and
                // reject an otherwise valid command with 12876600 when the limit is small. This
                // projection has a single one ($map), which the context can afford on its own.
                // The _id query exercises the path where the shape is built for key registration.
                assert.commandWorked(
                    testDB.runCommand({
                        findAndModify: collName,
                        query: {_id: 1001},
                        update: [{$set: {y: 1}}],
                        fields: kProjection,
                        new: true,
                    }),
                );

                // A non-_id query also builds the shape to compute the query shape hash. This is the
                // remove branch.
                assert.commandWorked(
                    testDB.runCommand({
                        findAndModify: collName,
                        query: {x: [1, 2]},
                        remove: true,
                        fields: kProjection,
                    }),
                );

                // The limit itself is still enforced: a projection with two memory-intensive
                // expressions ($map and the literal array) must fail.
                assert.commandWorked(coll.insertOne({_id: 1002, x: [1], y: 0}));
                const res = testDB.runCommand({
                    findAndModify: collName,
                    query: {_id: 1002},
                    update: [{$set: {y: 1}}],
                    fields: {y: {$map: {input: [1], in: "$$this"}}},
                    new: true,
                });
                // Query stats errors are command-fatal in debug builds, and also when
                // 'internalQueryStatsErrorsAreCommandFatal' is set. Query stats skips projections
                // the executor rejects, so the executor's own error is reported either way.
                const errorsAreFatal = assert.commandWorked(
                    testDB.adminCommand({
                        getParameter: 1,
                        internalQueryStatsErrorsAreCommandFatal: 1,
                    }),
                ).internalQueryStatsErrorsAreCommandFatal;
                const expectedCode =
                    testDB.adminCommand("buildInfo").debug || errorsAreFatal ? 12876600 : 12876600;
                assert.commandFailedWithCode(res, expectedCode);
            },
            {[kMemoryIntensiveLimitParam]: 1},
        );
    });

    it("reports the command's own error for an invalid projection", function () {
        const {conn, testDB, collName} = ctxFn();
        // Must fail with the projection's own error, not QueryStatsFailedToRecord.
        runWithKnobs(
            testDB,
            () => {
                const cases = [
                    {fields: {delta: 0, a: 1}, update: {$set: {y: 1}}, code: 31253},
                    {fields: {"$sqrt": 1}, remove: true, code: 16410},
                ];
                for (const {code, ...cmd} of cases) {
                    assert.commandFailedWithCode(
                        testDB.runCommand({findAndModify: collName, query: {x: 1}, ...cmd}),
                        code,
                    );
                }
                assert.eq(getFindAndModifyQueryStats(conn, collName).length, 0);
            },
            {internalQueryStatsErrorsAreCommandFatal: true},
        );
    });
}

describe("findAndModify query stats on a standalone mongod", function () {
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

    runFindAndModifyTests(() => ({conn: fixture, testDB, coll, collName}));
});

describeWriteCmdQueryStatsReplicaSetTests(
    "findAndModify query stats on a replica set",
    function (ctxFn) {
        runFindAndModifyTests(ctxFn);
    },
);
