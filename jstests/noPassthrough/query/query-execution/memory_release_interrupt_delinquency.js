/**
 * Verifies that mandatory memory releases do not add interrupt delinquency. The failpoint sets
 * known counters and backdates the accounting window; the counters must remain unchanged.
 *
 * @tags: [requires_persistence, requires_sbe]
 */

import {withFailPoint} from "jstests/libs/fail_point_util.js";
import {findMatchingLogLine} from "jstests/libs/log.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getSbePlanStages} from "jstests/libs/query/sbe_explain_helpers.js";

// Use a one-hour threshold so unrelated scheduling delays cannot add delinquency. The failpoint
// backdates the window by twice this interval, making an unreset window deterministically overdue.
const delinquentIntervalMs = 60 * 60 * 1000;
const failPointName =
    "setOverdueInterruptCheckMetricsInRunWithoutInterruptionExceptAtGlobalShutdown";
// Set known nonzero baseline metrics so exact assertions detect any additional delinquency. The
// backdated window changes those metrics at operation completion unless cleanup resets it.
const failPointData = {
    overdueInterruptChecks: 3,
    overdueInterruptTotalMillis: 300,
    overdueInterruptApproxMaxMillis: 200,
    interruptCheckWindowStartTimeMillisAgo: 2 * delinquentIntervalMs,
};

function getFailPointTimesEntered(db) {
    const parameter = `failpoint.${failPointName}`;
    return assert.commandWorked(db.adminCommand({getParameter: 1, [parameter]: 1}))[parameter]
        .timesEntered;
}

function runAggregationWithDelinquencyMetrics(conn, db, coll, pipeline, comment) {
    let failPointEntries = 0;
    const results = withFailPoint(
        conn,
        failPointName,
        (failPoint) => {
            const results = coll.aggregate(pipeline, {allowDiskUse: true, comment}).toArray();
            failPointEntries = getFailPointTimesEntered(db) - failPoint.timesEntered;
            return results;
        },
        {data: failPointData, failPointMode: {times: 1}},
    );

    assert.gt(failPointEntries, 0, "aggregation did not execute the delinquency failpoint", {
        comment,
    });
    const globalLog = assert.commandWorked(db.adminCommand({getLog: "global"}));
    const line = findMatchingLogLine(globalLog.log, {
        msg: "Slow query",
        comment,
        command: "aggregate",
    });
    assert.neq(line, null, "slow query log line for the aggregation not found", {comment});
    const parsedLine = JSON.parse(line);
    const delinquencyInfo = parsedLine.attr.delinquencyInfo;
    assert(delinquencyInfo, "aggregation did not report the failpoint's delinquency metrics", {
        parsedLine,
    });
    assert.eq(
        delinquencyInfo.overdueInterruptChecks,
        failPointData.overdueInterruptChecks,
        "memory release added an overdue interrupt check",
        {parsedLine},
    );
    assert.eq(
        delinquencyInfo.overdueInterruptTotalMillis,
        failPointData.overdueInterruptTotalMillis,
        "memory release added overdue interrupt time",
        {parsedLine},
    );
    assert.eq(
        delinquencyInfo.overdueInterruptApproxMaxMillis,
        failPointData.overdueInterruptApproxMaxMillis,
        "memory release changed the maximum overdue interrupt time",
        {parsedLine},
    );
    return results;
}

describe("memory release interrupt delinquency", function () {
    let conn;
    let db;
    const numDocs = 8;

    before(function () {
        conn = MongoRunner.runMongod({
            setParameter: {
                featureFlagRecordDelinquentMetrics: true,
                featureFlagSbeFull: true,
                internalQueryFrameworkControl: "trySbeEngine",
                internalQueryFacetBufferSizeBytes: 1,
                internalQuerySlotBasedExecutionHashAggApproxMemoryUseInBytesBeforeSpill: 1,
                internalQuerySlotBasedExecutionHashAggMemoryCheckPerAdvanceAtMost: 1,
                internalQuerySlotBasedExecutionHashAggMemoryCheckPerAdvanceAtLeast: 1,
                // Only the failpoint-backdated window should be able to add delinquency.
                overdueInterruptCheckIntervalMillis: delinquentIntervalMs,
                overdueInterruptCheckSamplingRate: 1.0,
            },
        });
        assert.neq(conn, null, "mongod failed to start");
        db = conn.getDB(jsTestName());

        assert.commandWorked(db.adminCommand({profile: 0, slowms: -1, sampleRate: 1}));
        const docs = Array.from({length: numDocs}, (_, i) => ({
            _id: i,
            k: i % 2,
            payload: "x".repeat(32),
        }));
        assert.commandWorked(db.source.insertMany(docs));
    });

    after(function () {
        if (conn) {
            MongoRunner.stopMongod(conn);
            conn = null;
        }
    });

    it("does not add delinquency during tee buffer cleanup between facet batches", function () {
        const pipeline = [
            {
                $facet: {
                    first: [{$match: {k: {$gte: 0}}}],
                    second: [{$match: {k: {$gte: 0}}}],
                },
            },
        ];
        const results = runAggregationWithDelinquencyMetrics(
            conn,
            db,
            db.source,
            pipeline,
            `${jsTestName()}-facet`,
        );
        assert.eq(results.length, 1, {results});
        assert.eq(results[0].first.length, numDocs, {results});
        assert.eq(results[0].second.length, numDocs, {results});
    });

    it("does not add delinquency during hash aggregation cleanup after spilling", function () {
        const pipeline = [{$group: {_id: "$k", c: {$sum: 1}}}, {$sort: {_id: 1}}];
        const explain = db.source
            .explain("executionStats")
            .aggregate(pipeline, {allowDiskUse: true});
        const groupStages = getSbePlanStages(explain, "group");
        assert.eq(groupStages.length, 1, {explain});
        assert(groupStages[0].usedDisk, {explain});

        const results = runAggregationWithDelinquencyMetrics(
            conn,
            db,
            db.source,
            pipeline,
            `${jsTestName()}-group`,
        );
        assert.eq(results, [
            {_id: 0, c: numDocs / 2},
            {_id: 1, c: numDocs / 2},
        ]);
    });
});
