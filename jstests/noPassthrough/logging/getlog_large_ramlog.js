/**
 * getLog over a RamLog holding more lines than fit in the reply budget must return a bounded reply
 * with the most recent lines, and leave the server responsive.
 *
 * Passes when getLog returns such a reply and the server keeps answering. A build that does not
 * bound the reply may never finish the getLog.
 *
 * @tags: [resource_intensive]
 */
import {afterEach, describe, it} from "jstests/libs/mochalite.js";

// The getLog reply budget is 32MB; 15 lines of ~10MB exceed both the budget and the 125MB
// BufBuilder limit the reply used to overflow past.
const kLineCount = 15;
const kLineBytes = 10 * 1024 * 1024;

describe("getLog over a large RamLog", function () {
    const mongod = MongoRunner.runMongod({
        useLogFiles: true,
        setParameter: {
            // Big enough to hold all the lines the test writes.
            ramLogMaxSizeBytes: 1024 * 1024 * 1024,
            // Keep the logMessage lines from being truncated to the default 10KB.
            maxLogSizeKB: 100 * 1024,
        },
    });
    let passed = false;

    it("returns a bounded reply", function () {
        const admin = mongod.getDB("admin");

        assert.commandWorked(admin.runCommand({ping: 1}));
        const small = assert.commandWorked(admin.runCommand({getLog: "global"}));
        assert(!small.hasOwnProperty("truncated"), "a reply within budget must not be truncated", {
            totalLinesWritten: small.totalLinesWritten,
            logLines: small.log.length,
        });

        // Fill the 'global' RamLog past the reply budget. Each line carries a distinct marker.
        for (let i = 1; i <= kLineCount; i++) {
            assert.commandWorked(
                admin.runCommand({logMessage: "fill_" + i + " " + "x".repeat(kLineBytes)}),
            );
        }

        // On a broken build this getLog may not finish; the marker write after it lets the parent
        // poll for completion. A working build must finish well inside the timeout.
        const awaitShell = startParallelShell(
            `
            const res = assert.commandWorked(
                db.getSiblingDB("admin").runCommand({getLog: "global"}));
            assert(res.log.length > 0);
            db.getSiblingDB("getlog_repro").marker.insertOne({done: true});
            `,
            mongod.port,
        );

        // A broken build also makes these reads fail with a socket timeout, which counts as the
        // symptom; the short socket timeout keeps each poll bounded.
        const poll = new Mongo(`mongodb://${mongod.host}/?socketTimeoutMS=5000`);
        assert.soon(
            () => {
                try {
                    return poll.getDB("getlog_repro").marker.find({}).itcount() > 0;
                } catch (e) {
                    return false;
                }
            },
            "getLog('global') over a large RamLog did not return within 60s",
            60 * 1000,
            1000,
        );
        awaitShell();

        const res = assert.commandWorked(admin.runCommand({getLog: "global"}));
        assert.eq(res.truncated, true, "expected the reply to be marked truncated", {
            totalLinesWritten: res.totalLinesWritten,
            logLines: res.log.length,
        });
        // The bounded reply keeps the most recent lines.
        assert(
            res.log.some((l) => l.includes("fill_" + kLineCount)),
            "newest line missing from the bounded reply",
            {logLines: res.log.length},
        );
        assert(
            !res.log.some((l) => l.includes("fill_1 ")),
            "oldest line should have been dropped from the bounded reply",
            {logLines: res.log.length},
        );

        assert.commandWorked(admin.runCommand({ping: 1}));
        passed = true;
    });

    afterEach(function () {
        if (!mongod) {
            return;
        }
        if (!passed) {
            // A server stuck in getLog ignores SIGTERM; force-kill so the failure is reported.
            MongoRunner.stopMongod(mongod, 9, {allowedExitCode: MongoRunner.EXIT_SIGKILL});
            return;
        }
        // On a working build the server must still shut down cleanly.
        MongoRunner.stopMongod(mongod);
    });
});
