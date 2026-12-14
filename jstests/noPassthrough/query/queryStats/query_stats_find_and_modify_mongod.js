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
import {getQueryStats, resetQueryStatsStore} from "jstests/libs/query/query_stats_utils.js";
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

function runFindAndModifyTests(ctxFn) {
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
                // 'internalQueryStatsErrorsAreCommandFatal' is set. Otherwise the query stats error
                // is swallowed and the executor's own projection parse reports the limit.
                const errorsAreFatal = assert.commandWorked(
                    testDB.adminCommand({
                        getParameter: 1,
                        internalQueryStatsErrorsAreCommandFatal: 1,
                    }),
                ).internalQueryStatsErrorsAreCommandFatal;
                const expectedCode =
                    testDB.adminCommand("buildInfo").debug || errorsAreFatal
                        ? ErrorCodes.QueryStatsFailedToRecord
                        : 12876600;
                assert.commandFailedWithCode(res, expectedCode);
            },
            {[kMemoryIntensiveLimitParam]: 1},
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
