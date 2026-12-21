/**
 * Smoke tests for PSAME's mongod startup, replication notifications, and shutdown ordering.
 * @tags: [requires_replication, requires_fcv_91]
 */

import {describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

function getLatestProcessLog(conn) {
    const lines = cat(conn.fullOptions.logFile)
        .split("\n")
        .filter((line) => line.trim().length > 0)
        .map((line) => JSON.parse(line));
    // --alwaysUseLogFiles appends on restart. Check only the most recent process's lifecycle.
    const started = lines.map((line) => line.id).lastIndexOf(4615611);
    assert.gte(started, 0, "Expected a mongod startup event");
    return lines.slice(started);
}

function getPSAMEMetrics(conn) {
    return assert.commandWorked(conn.adminCommand({serverStatus: 1})).metrics.persistentStats.PSAME;
}

function assertWorkerStarted(conn, expectedPrimary) {
    assert.soon(
        () => {
            const {isRunning, isPrimary} = getPSAMEMetrics(conn);
            return Number(isRunning) === 1 && Number(isPrimary) === Number(expectedPrimary);
        },
        () => ({expectedPrimary, metrics: getPSAMEMetrics(conn)}),
    );
    assert.soon(() => {
        const workers = conn
            .getDB("admin")
            .aggregate([
                {$currentOp: {allUsers: true, idleConnections: true}},
                {$match: {desc: "PSAMEWorker"}},
            ])
            .toArray();
        return workers.length === 1;
    }, "Expected exactly one PSAME worker");
}

function assertWorkerStoppedBeforeStorage(conn) {
    const lines = getLatestProcessLog(conn);
    assert.eq(1, lines.filter((line) => line.id === 13542012).length);
    const stopped = lines.findIndex((line) => line.id === 13542012);
    const storageShutdown = lines.findIndex((line) => line.id === 4784930);
    assert.gt(storageShutdown, stopped, "PSAME must stop before the storage engine");
}

describe("PSAME mongod lifecycle", function () {
    it("starts and shuts down on a standalone, including after restart", function () {
        let conn = MongoRunner.runMongod({useLogFiles: true});
        assert.neq(null, conn);
        try {
            assertWorkerStarted(conn, true);
        } finally {
            MongoRunner.stopMongod(conn);
        }
        assertWorkerStoppedBeforeStorage(conn);

        conn = MongoRunner.runMongod({restart: conn, useLogFiles: true});
        assert.neq(null, conn);
        try {
            assertWorkerStarted(conn, true);
        } finally {
            MongoRunner.stopMongod(conn);
        }
        assertWorkerStoppedBeforeStorage(conn);
    });

    it("starts the worker even when PSAME is disabled and uses it after runtime enablement", function () {
        const conn = MongoRunner.runMongod({
            useLogFiles: true,
            setParameter: {
                featureFlagPSAME: false,
                featureFlagPersistentStats: true,
                "failpoint.hangPSAMEWorkerBeforeDequeue": {mode: "alwaysOn"},
            },
        });
        assert.neq(null, conn);
        try {
            // Explicitly disable automation so this test does not depend on its default.
            assert.commandWorked(
                conn.adminCommand({
                    setClusterParameter: {persistentStatsAutomation: {enabled: false}},
                }),
            );
            assertWorkerStarted(conn, true);
            assert.commandWorked(
                conn.adminCommand({
                    waitForFailPoint: "hangPSAMEWorkerBeforeDequeue",
                    timesEntered: 1,
                    maxTimeMS: 30 * 1000,
                }),
            );
            const coll = conn.getDB(jsTestName()).runtimeEnablement;
            const queueDepth = () => Number(getPSAMEMetrics(conn).queueDepth);
            const beforeSeed = queueDepth();
            assert.commandWorked(coll.insertMany(Array.from({length: 100}, () => ({}))));
            assert.eq(beforeSeed, queueDepth(), "Disabled PSAME should not schedule a refresh");

            assert.commandWorked(
                conn.adminCommand({
                    setClusterParameter: {persistentStatsAutomation: {enabled: true}},
                }),
            );
            assert.commandWorked(conn.adminCommand({setParameter: 1, featureFlagPSAME: true}));
            const before = queueDepth();
            // The first tracked write must exceed 10% of the post-insert count (120).
            assert.commandWorked(coll.insertMany(Array.from({length: 20}, () => ({}))));
            assert.eq(before + 1, queueDepth(), "Expected a queued collection refresh");
            assert.commandWorked(
                conn.adminCommand({
                    configureFailPoint: "hangPSAMEWorkerBeforeDequeue",
                    mode: "off",
                }),
            );
            // Collection refresh execution is implemented separately. Here we verify the wired
            // worker becomes runnable and consumes the request after runtime enablement.
            assert.soon(() => queueDepth() === 0, "PSAME did not consume the queued refresh");
            assertWorkerStarted(conn, true);
        } finally {
            MongoRunner.stopMongod(conn);
        }
        assertWorkerStoppedBeforeStorage(conn);
    });

    it("interrupts a paused standalone worker during shutdown", function () {
        const conn = MongoRunner.runMongod({
            useLogFiles: true,
            setParameter: {"failpoint.hangPSAMEWorkerBeforeDequeue": {mode: "alwaysOn"}},
        });
        assert.neq(null, conn);
        try {
            assertWorkerStarted(conn, true);
            assert.commandWorked(
                conn.adminCommand({
                    waitForFailPoint: "hangPSAMEWorkerBeforeDequeue",
                    timesEntered: 1,
                    maxTimeMS: 30 * 1000,
                }),
            );
        } finally {
            // Leave the failpoint armed so shutdown must interrupt the worker's operation context.
            MongoRunner.stopMongod(conn);
        }
        assertWorkerStoppedBeforeStorage(conn);
    });

    it("schedules sample persistence when query planning misses a persisted sample", function () {
        const conn = MongoRunner.runMongod({
            useLogFiles: true,
            setParameter: {
                featureFlagPSAME: true,
                featureFlagPersistentStats: true,
                featureFlagCostBasedRanker: true,
                internalQueryPlanRanker: "costBased",
                internalQueryCBRCEMode: "samplingCE",
                internalQuerySamplingCEMethod: "random",
                internalQuerySamplingBySequentialScan: false,
                internalQuerySamplingByStrides: false,
                internalSamplingSizeOverride: 100,
                // Keep the sample persistence task queued until we verify its scheduling.
                "failpoint.hangPSAMEWorkerBeforeDequeue": {mode: "alwaysOn"},
            },
        });
        assert.neq(null, conn);
        try {
            assertWorkerStarted(conn, true);
            assert.commandWorked(
                conn.adminCommand({
                    waitForFailPoint: "hangPSAMEWorkerBeforeDequeue",
                    timesEntered: 1,
                    maxTimeMS: 30 * 1000,
                }),
            );
            // Prevent the setup writes from scheduling a collection-staleness refresh.
            assert.commandWorked(
                conn.adminCommand({
                    setClusterParameter: {persistentStatsAutomation: {enabled: false}},
                }),
            );
            const db = conn.getDB(jsTestName());
            const coll = db.sampleMiss;
            assert.commandWorked(
                coll.insertMany(Array.from({length: 2000}, (_, i) => ({_id: i, a: i}))),
            );
            // This fresh database has no persisted sample for the query to load.
            assert.eq(0, db.getCollectionInfos({name: "system.stats.samples"}).length);
            assert.commandWorked(
                conn.adminCommand({
                    setClusterParameter: {persistentStatsAutomation: {enabled: true}},
                }),
            );

            const before = assert.commandWorked(conn.adminCommand({serverStatus: 1})).metrics;
            // Explain forces query planning even if a cached plan could otherwise be used.
            const explain = coll.find({a: {$gte: 1000}}).explain();
            const metadata = explain.queryPlanner.ceSamplingMetadata[coll.getFullName()];
            assert.eq("onTheFly", metadata.sampleSource, "Expected a persisted-sample miss", {
                explain,
            });
            const after = assert.commandWorked(conn.adminCommand({serverStatus: 1})).metrics;
            assert.eq(
                Number(before.query.sampling.persistentSample.misses) + 1,
                Number(after.query.sampling.persistentSample.misses),
                "Expected one persisted-sample lookup miss",
            );
            assert.eq(
                Number(before.persistentStats.PSAME.queueDepth) + 1,
                Number(after.persistentStats.PSAME.queueDepth),
                "Expected the sample miss to schedule one sample persistence task",
            );
        } finally {
            try {
                // TODO SERVER-141249: Remove this disablement once the sample persistence task
                // includes the expectedUuid required by SampleManager::refresh(). Disabling
                // automation before releasing the failpoint makes the worker skip the task,
                // avoiding that assertion while this test verifies only miss-triggered scheduling.
                assert.commandWorked(
                    conn.adminCommand({
                        setClusterParameter: {persistentStatsAutomation: {enabled: false}},
                    }),
                );
                assert.commandWorked(
                    conn.adminCommand({
                        configureFailPoint: "hangPSAMEWorkerBeforeDequeue",
                        mode: "off",
                    }),
                );
            } finally {
                MongoRunner.stopMongod(conn);
            }
        }
        assertWorkerStoppedBeforeStorage(conn);
    });

    it("retains one worker across secondary startup, step-up, and step-down", function () {
        const rst = new ReplSetTest({nodes: 2, nodeOptions: {useLogFiles: true}});
        rst.startSet();
        try {
            try {
                rst.initiate();
                const primary = rst.getPrimary();
                const secondary = rst.getSecondary();
                assertWorkerStarted(primary, true);
                assertWorkerStarted(secondary, false);

                rst.stepUp(secondary);
                assert.eq(secondary, rst.getPrimary());
                rst.awaitSecondaryNodes();
                assertWorkerStarted(secondary, true);
                assertWorkerStarted(primary, false);
            } finally {
                // Defer dbpath cleanup until we've checked the shutdown logs on both nodes.
                rst.stopSet(undefined, false, {noCleanData: true});
            }
            for (const node of rst.nodes) {
                assertWorkerStoppedBeforeStorage(node);
            }
        } finally {
            for (const node of rst.nodes) {
                resetDbpath(node.dbpath);
            }
        }
    });
});
