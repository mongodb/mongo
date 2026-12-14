/**
 * Tests that OpenTelemetry metrics registered with ServerStatusOptions are reported under the
 * expected serverStatus paths.
 *
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";

describe("OTel metrics reported under serverStatus", function () {
    before(function () {
        this.mongod = MongoRunner.runMongod();
        assert.commandWorked(this.mongod.getDB(jsTestName()).runCommand({ping: 1}));
    });

    after(function () {
        MongoRunner.stopMongod(this.mongod);
    });

    it("reports replicatedFastCount.tailer.isRunning under metrics.replicatedFastCount", function () {
        // replicatedFastCount.tailer.isRunning is an OTel gauge registered with
        // serverStatusOptions. Its value is 0 on a plain mongod (the background thread is not
        // running), but it must be present and non-negative to confirm the serverStatusOptions
        // adapter is wired up correctly.
        const metrics = this.mongod.getDB(jsTestName()).serverStatus().metrics;
        assert.gte(
            metrics.replicatedFastCount.tailer.isRunning,
            0,
            "Expected metrics.replicatedFastCount.tailer.isRunning to be present and non-negative",
            {replicatedFastCount: metrics.replicatedFastCount},
        );
    });

    it("reports the internode hash mismatch counters under metrics.repl.internodeConsistency", function () {
        // These counters only advance when a non-primary disagrees with a document hash the primary
        // recorded, so on a plain mongod they must be present and zero.
        const metrics = this.mongod.getDB(jsTestName()).serverStatus().metrics;
        const hashMismatch = metrics.repl.internodeConsistency.hashMismatch;
        for (const opType of ["insert", "update", "delete"]) {
            assert.eq(
                hashMismatch[opType],
                0,
                `Expected ${opType} counter to be present and zero`,
                {
                    hashMismatch,
                },
            );
        }
    });

    it("reports the egress resolution and SSL operation counters under metrics.network.egress", function () {
        // A standalone mongod never dials a peer, so these must be present and zero.
        const egress = this.mongod.getDB(jsTestName()).serverStatus().metrics.network.egress;
        for (const counter of ["resolutionOperations", "sslOperations"]) {
            assert.eq(egress[counter], 0, `Expected ${counter} to be present and zero`, {egress});
        }
    });

    it("reports the member opTime regression counter under metrics.repl.memberOpTimeWentBackInTime", function () {
        // This counter only advances when a member reports a lastWritten opTime lower than the one
        // it reported in its previous heartbeat response, so on a standalone mongod it will be zero.
        const metrics = this.mongod.getDB(jsTestName()).serverStatus().metrics;
        assert.eq(
            metrics.repl.memberOpTimeWentBackInTime,
            0,
            "Expected memberOpTimeWentBackInTime counter to be present and zero",
            {repl: metrics.repl},
        );
    });

    it("reports the seconds-behind-max gauge under metrics.repl.approxSecondsMemberOpTimeBehindMax", function () {
        // This gauge holds how far behind its highest reported lastWritten opTime a member is; on a
        // standalone mongod no member data exists, so it must be present and zero.
        const metrics = this.mongod.getDB(jsTestName()).serverStatus().metrics;
        assert.eq(
            metrics.repl.approxSecondsMemberOpTimeBehindMax,
            0,
            "Expected approxSecondsMemberOpTimeBehindMax gauge to be present and zero",
            {repl: metrics.repl},
        );
    });

    it("reports the caught-up-to-max counter under metrics.repl.memberOpTimeCaughtUpToMax", function () {
        // This counter only advances when a member that was behind its highest reported lastWritten
        // opTime reports one at least as high again, so on a standalone mongod it will be zero.
        const metrics = this.mongod.getDB(jsTestName()).serverStatus().metrics;
        assert.eq(
            metrics.repl.memberOpTimeCaughtUpToMax,
            0,
            "Expected memberOpTimeCaughtUpToMax counter to be present and zero",
            {repl: metrics.repl},
        );
    });
});
