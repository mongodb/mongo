/**
 * Verifies that shard-side distinct checks for interrupt while expanding and deduplicating arrays.
 * Uses real queries with the default 30ms overdue threshold, without failpoints or sleeps.
 */

import {findMatchingLogLine} from "jstests/libs/log.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";

const numArrayElements = 1500000;
const numUniqueElements = 100000;
const distinctComment = jsTestName() + "-COMMENT";

function getDistinctLogLine(db, comment) {
    const globalLog = assert.commandWorked(db.adminCommand({getLog: "global"}));
    const line = findMatchingLogLine(globalLog.log, {
        msg: "Slow query",
        type: "command",
        command: "distinct",
        comment,
    });
    assert.neq(line, null, "slow query log line for distinct not found", {comment});
    return JSON.parse(line);
}

function assertNoOverdueInterrupts(parsedLine) {
    const delinquencyInfo = parsedLine.attr.delinquencyInfo;
    assert(
        !delinquencyInfo || !delinquencyInfo.overdueInterruptChecks,
        "distinct was overdue on checking interrupts",
        {parsedLine},
    );
}

describe("distinct per-document array expansion interrupt checking", function () {
    let conn;
    let db;

    before(function () {
        conn = MongoRunner.runMongod({
            setParameter: {
                featureFlagRecordDelinquentMetrics: true,
                overdueInterruptCheckSamplingRate: 1.0,
            },
        });
        assert.neq(conn, null, "mongod failed to start");
        db = conn.getDB(jsTestName());

        const values = Array.from({length: numArrayElements}, (_, i) => i % 2 === 0);
        assert.commandWorked(db.coll.insertOne({_id: 1, a: values}));
        // Warm storage and allocator state so the measured command isolates the expansion loop.
        assert.commandWorked(db.runCommand({distinct: db.coll.getName(), key: "a"}));
        assert.commandWorked(db.adminCommand({profile: 0, slowms: -1}));
    });

    after(function () {
        if (conn) {
            MongoRunner.stopMongod(conn);
            conn = null;
        }
    });

    it("checks while extracting a large repeated-value array", function () {
        const result = assert.commandWorked(
            db.runCommand({
                distinct: db.coll.getName(),
                key: "a",
                comment: distinctComment,
            }),
        );
        assert.eq(result.values.length, 2, {result});

        const parsedLine = getDistinctLogLine(db, distinctComment);
        jsTest.log.info("repeated-value distinct slow query log line", {parsedLine});
        assert.eq(parsedLine.attr.planSummary, "COLLSCAN", {parsedLine});
        assert.eq(parsedLine.attr.docsExamined, 1, {parsedLine});
        assert.eq(parsedLine.attr.nreturned, 2, {parsedLine});
        assertNoOverdueInterrupts(parsedLine);
        assert.gte(
            parsedLine.attr.numInterruptChecks,
            numArrayElements,
            "array extraction did not check for interrupt on every element",
            {parsedLine},
        );
    });

    it("checks while extracting and deduplicating a large unique-value array", function () {
        const values = Array.from({length: numUniqueElements}, (_, i) => i);
        assert.commandWorked(db.uniqueColl.insertOne({_id: 1, a: values}));
        const comment = distinctComment + "-UNIQUE";
        const result = assert.commandWorked(
            db.runCommand({
                distinct: db.uniqueColl.getName(),
                key: "a",
                comment,
            }),
        );
        assert.eq(result.values.length, numUniqueElements, {numValues: result.values.length});

        const parsedLine = getDistinctLogLine(db, comment);
        jsTest.log.info("unique-value distinct slow query log line", {parsedLine});
        assert.eq(parsedLine.attr.planSummary, "COLLSCAN", {parsedLine});
        assert.eq(parsedLine.attr.docsExamined, 1, {parsedLine});
        assert.eq(parsedLine.attr.nreturned, numUniqueElements, {parsedLine});
        // Large-result teardown is tracked separately by SERVER-139113, so only check frequency.
        assert.gte(
            parsedLine.attr.numInterruptChecks,
            2 * numUniqueElements,
            "extraction and deduplication did not each check for interrupt on every element",
            {parsedLine},
        );
    });
});
