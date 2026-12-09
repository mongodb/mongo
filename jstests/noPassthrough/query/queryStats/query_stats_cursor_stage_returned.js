/**
 * Tests that 'cursorStageReturned', the number of documents returned by the data access plan, is
 * reported in the slow query log and in $queryStats for operations that run as an aggregation,
 * including pipelines whose later stages change the number of documents, such as $group, $unwind
 * and $lookup.
 *
 * @tags: [requires_fcv_91]
 */
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {
    getQueryExecMetrics,
    getQueryStatsAggCmd,
    getQueryStatsFindCmd,
    getSlowQueryLogs,
    resetQueryStatsStore,
    runOnReplsetAndShardedCluster,
} from "jstests/libs/query/query_stats_utils.js";

const kNumDocs = 2000;
const kNumShipped = 200;
const kNumCustomers = 20;
// More than one batch, so that a remote $lookup reads its foreign documents over several batches.
const kNumReadingsPerCustomer = 150;

function setUpCollections(testDB, test) {
    const coll = testDB[jsTestName()];
    const foreignColl = testDB[jsTestName() + "_foreign"];
    coll.drop();
    foreignColl.drop();

    const docs = [];
    for (let i = 0; i < kNumDocs; ++i) {
        docs.push({
            _id: i,
            status: i % (kNumDocs / kNumShipped) === 0 ? "shipped" : "pending",
            customerId: i % kNumCustomers,
            items: [1, 2],
        });
    }
    assert.commandWorked(coll.insertMany(docs));

    const customers = [];
    for (let i = 0; i < kNumCustomers; ++i) {
        customers.push({_id: i, region: i % 2});
    }
    assert.commandWorked(foreignColl.insertMany(customers));

    const remoteForeignColl = testDB[jsTestName() + "_remote_foreign"];
    remoteForeignColl.drop();
    const readings = [];
    for (let i = 0; i < kNumCustomers; ++i) {
        for (let j = 0; j < kNumReadingsPerCustomer; ++j) {
            readings.push({_id: i * kNumReadingsPerCustomer + j, customerId: i, reading: j});
        }
    }
    assert.commandWorked(remoteForeignColl.insertMany(readings));

    // On a sharded cluster, spread the collection over both shards so the value is rolled up from
    // more than one shard.
    if (test instanceof ShardingTest) {
        assert.commandWorked(
            testDB.adminCommand({shardCollection: coll.getFullName(), key: {_id: 1}}),
        );
        assert.commandWorked(
            testDB.adminCommand({split: coll.getFullName(), middle: {_id: kNumDocs / 2}}),
        );
        assert.commandWorked(
            testDB.adminCommand({
                moveChunk: coll.getFullName(),
                find: {_id: kNumDocs / 2},
                to: test.shard1.shardName,
                _waitForDelete: true,
            }),
        );

        // Keep this foreign collection off the primary shard, so that a $lookup running there reads
        // it through a cursor on the other shard.
        assert.commandWorked(
            testDB.adminCommand({shardCollection: remoteForeignColl.getFullName(), key: {_id: 1}}),
        );
        assert.commandWorked(
            testDB.adminCommand({
                moveChunk: remoteForeignColl.getFullName(),
                find: {_id: 0},
                to: test.shard1.shardName,
                _waitForDelete: true,
            }),
        );
    }
    return coll;
}

const kPipelines = {
    matchGroup: [{$match: {status: "shipped"}}, {$group: {_id: "$customerId", n: {$sum: 1}}}],
    matchGroupSortLimit: [
        {$match: {status: "shipped"}},
        {$group: {_id: "$customerId", n: {$sum: 1}}},
        {$sort: {n: -1}},
        {$limit: 5},
    ],
    matchUnwindGroup: [
        {$match: {status: "shipped"}},
        {$unwind: "$items"},
        {$group: {_id: "$items", n: {$sum: 1}}},
    ],
    matchLookupUnwindGroup: [
        {$match: {status: "shipped"}},
        {
            $lookup: {
                from: jsTestName() + "_foreign",
                localField: "customerId",
                foreignField: "_id",
                as: "customer",
            },
        },
        {$unwind: "$customer"},
        {$group: {_id: "$customer.region", n: {$sum: 1}}},
    ],
    // The foreign documents read from another shard are not part of the data access plan.
    matchLookupRemoteForeignUnwindGroup: [
        {$match: {status: "shipped"}},
        {
            $lookup: {
                from: jsTestName() + "_remote_foreign",
                localField: "customerId",
                foreignField: "customerId",
                as: "readings",
            },
        },
        {$unwind: "$readings"},
        {$group: {_id: "$readings.reading", n: {$sum: 1}}},
    ],
};

function getQueryStatsEntry(testDB, coll) {
    const entries = getQueryStatsAggCmd(testDB, {collName: coll.getName()});
    assert.eq(entries.length, 1, entries);
    return entries[0];
}

function getSlowQueryCursorStageReturned(testDB, comment) {
    const logs = getSlowQueryLogs(testDB, comment, {commandType: "aggregate"});
    assert.eq(logs.length, 1, logs);
    return logs[0].attr.cursorStageReturned;
}

/**
 * Returns the slow query log lines of the command with the given comment and of its getMores.
 */
function getSlowQueryLogsForComment(testDB, comment) {
    return assert
        .commandWorked(testDB.adminCommand({getLog: "global"}))
        .log.map((line) => JSON.parse(line))
        .filter(
            (entry) =>
                entry.msg === "Slow query" &&
                entry.attr.command &&
                (entry.attr.command.comment === comment ||
                    (entry.attr.originatingCommand &&
                        entry.attr.originatingCommand.comment === comment)),
        );
}

function runTest(conn, test) {
    const testDB = conn.getDB("test");
    const coll = setUpCollections(testDB, test);
    // Log every operation as slow.
    assert.commandWorked(testDB.setProfilingLevel(0, {slowms: -1}));

    for (const [name, pipeline] of Object.entries(kPipelines)) {
        resetQueryStatsStore(conn, "1%");
        assert.commandWorked(testDB.adminCommand({clearLog: "global"}));

        const comment = `${jsTestName()}_${name}`;
        coll.aggregate(pipeline, {comment}).toArray();

        assert.eq(getSlowQueryCursorStageReturned(testDB, comment), kNumShipped, name);
        const queryExecMetrics = getQueryExecMetrics(getQueryStatsEntry(testDB, coll).metrics);
        assert.eq(queryExecMetrics.cursorStageReturned.sum, kNumShipped, {name, queryExecMetrics});
    }

    // The value is reported per command on getMore, and summed over the cursor in $queryStats.
    {
        resetQueryStatsStore(conn, "1%");
        assert.commandWorked(testDB.adminCommand({clearLog: "global"}));

        const comment = `${jsTestName()}_getMore`;
        const batchSize = 50;
        const results = coll
            .aggregate([{$match: {status: "shipped"}}, {$project: {customerId: 1}}], {
                comment,
                cursor: {batchSize},
            })
            .toArray();
        assert.eq(results.length, kNumShipped);

        const logs = getSlowQueryLogsForComment(testDB, comment);
        const total = logs.reduce((sum, entry) => sum + (entry.attr.cursorStageReturned || 0), 0);
        assert.eq(total, kNumShipped, logs);
        assert(
            logs.some((entry) => entry.attr.command.getMore !== undefined),
            "expected at least one getMore log line: " + tojson(logs),
        );

        const queryExecMetrics = getQueryExecMetrics(getQueryStatsEntry(testDB, coll).metrics);
        assert.eq(queryExecMetrics.cursorStageReturned.sum, kNumShipped, queryExecMetrics);
    }

    // A find on a collection does not run as an aggregation and does not report it: there it would
    // equal nreturned.
    {
        resetQueryStatsStore(conn, "1%");
        assert.commandWorked(testDB.adminCommand({clearLog: "global"}));

        const comment = `${jsTestName()}_find`;
        assert.eq(coll.find({status: "shipped"}).comment(comment).itcount(), kNumShipped);

        const logs = getSlowQueryLogs(testDB, comment, {commandType: "find"});
        assert.eq(logs.length, 1, logs);
        assert.eq(logs[0].attr.cursorStageReturned, undefined, logs);

        const entries = getQueryStatsFindCmd(conn, {collName: coll.getName()});
        assert.eq(entries.length, 1, entries);
        const queryExecMetrics = getQueryExecMetrics(entries[0].metrics);
        assert.eq(queryExecMetrics.cursorStageReturned, undefined, queryExecMetrics);
    }

    // A find on a view runs as an aggregation, so it reports it, on the first batch and on getMores.
    {
        assert.commandWorked(testDB.adminCommand({clearLog: "global"}));
        const view = testDB[jsTestName() + "_view"];
        view.drop();
        assert.commandWorked(testDB.createView(view.getName(), coll.getName(), []));

        const comment = `${jsTestName()}_findOnView`;
        const results = view.find({status: "shipped"}).comment(comment).batchSize(50).toArray();
        assert.eq(results.length, kNumShipped);

        const logs = getSlowQueryLogsForComment(testDB, comment);
        assert(
            logs.some((entry) => entry.attr.command.find !== undefined),
            "expected the find log line: " + tojson(logs),
        );
        assert(
            logs.some((entry) => entry.attr.command.getMore !== undefined),
            "expected at least one getMore log line: " + tojson(logs),
        );
        const total = logs.reduce((sum, entry) => sum + (entry.attr.cursorStageReturned || 0), 0);
        assert.eq(total, kNumShipped, logs);
    }
}

runOnReplsetAndShardedCluster(runTest);
