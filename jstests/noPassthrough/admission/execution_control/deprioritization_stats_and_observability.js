/**
 * Tests execution control observability features including algorithm reporting, deprioritized
 * operation statistics, and diagnostic information in serverStatus, $currentOp, and logs.
 *
 * @tags: [
 *   # The test deploys replica sets with execution control concurrency adjustment configured by
 *   # each test case, which should not be overwritten and expect to have 'throughputProbing' as
 *   # default.
 *   incompatible_with_execution_control_with_prioritization,
 * ]
 */

import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {findMatchingLogLine} from "jstests/libs/log.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {getQueryExecMetrics, getQueryStats} from "jstests/libs/query/query_stats_utils.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {
    getExecutionControlStats,
    getTotalDeprioritizationCount,
    holdTicketsAfterAcquisition,
    insertTestDocuments,
    kFixedConcurrentTransactionsAlgorithm,
    kThroughputProbingAlgorithm,
    setBackgroundTaskDeprioritization,
    setDeprioritizationGate,
    setExecutionControlAlgorithm,
    setExecutionControlReadMaxQueueDepth,
    setExecutionControlReadLowPriorityMaxQueueDepth,
    setHeuristicDeprioritization,
    setHeuristicDeprioritizationThreshold,
} from "jstests/noPassthrough/admission/execution_control/libs/execution_control_helper.js";

describe("Execution control statistics and observability", function () {
    function runNonDeprioritizedFind(coll) {
        return coll.find({_id: -1}).itcount();
    }

    // Holds the tickets of operations with this comment for longer than the yield period used by
    // these tests, so their admissions count towards the deprioritization threshold.
    const kHoldTimeMS = 10;

    function runDeprioritizedFind(coll, comment) {
        const holdFp = holdTicketsAfterAcquisition(coll.getDB().getMongo(), {
            holdTimeMS: kHoldTimeMS,
            comment,
        });
        try {
            return coll.find().hint({$natural: 1}).comment(comment).batchSize(3).toArray();
        } finally {
            holdFp.off();
        }
    }

    // Lower bounds (microseconds) for the per-queue wait-time histogram buckets, matching
    // QueueWaitTimeHistogram::partitions() in execution_control_stats.h. The implicit leading 0
    // bucket counts operations that did not wait.
    const kQueueWaitTimeHistogramLowerBounds = [
        0, 1, 10, 25, 50, 100, 250, 500, 1000, 2500, 5000, 10000, 25000, 50000, 100000, 250000,
        500000, 1000000, 2500000, 5000000, 10000000,
    ];

    function assertQueueWaitTimeHistogramSchema(queueStats, label) {
        assert(
            queueStats.hasOwnProperty("queueWaitTimeMicros"),
            `Missing queueWaitTimeMicros in ${label}`,
            {queueStats},
        );
        const histogram = queueStats.queueWaitTimeMicros;
        assert(Array.isArray(histogram), `queueWaitTimeMicros should be an array in ${label}`, {
            histogram,
        });
        assert.eq(
            histogram.length,
            kQueueWaitTimeHistogramLowerBounds.length,
            `Unexpected number of histogram buckets in ${label}`,
            {histogram},
        );
        histogram.forEach((bucket, i) => {
            assert(
                bucket.hasOwnProperty("lowerBound") && bucket.hasOwnProperty("count"),
                `Bucket ${i} missing lowerBound/count in ${label}`,
                {bucket},
            );
            assert.eq(
                bucket.lowerBound,
                kQueueWaitTimeHistogramLowerBounds[i],
                `Unexpected lowerBound for bucket ${i} in ${label}`,
                {bucket},
            );
        });
    }

    // Returns the total number of samples recorded across all buckets of a queue's wait-time
    // histogram. Bucket counts are monotonically increasing, so this is safe to diff over time.
    function sumQueueWaitTimeHistogram(queueStats) {
        return queueStats.queueWaitTimeMicros.reduce((total, bucket) => total + bucket.count, 0);
    }

    describe("Execution control algorithm and prioritization reporting in serverStatus", function () {
        let replTest, mongod, db;
        const kNumReadTickets = 5;
        const kNumWriteTickets = 5;

        function verifyTicketAggregationStats(assertFunc, obj1, obj2) {
            // Step 1: ensure the statistic schema is correct.
            assert.eq(true, obj1.hasOwnProperty("available"));
            assert.eq(true, obj1.hasOwnProperty("out"));
            assert.eq(true, obj1.hasOwnProperty("totalTickets"));
            assert.eq(true, obj2.hasOwnProperty("available"));
            assert.eq(true, obj2.hasOwnProperty("out"));
            assert.eq(true, obj2.hasOwnProperty("totalTickets"));
            // Step 2: compare the statistics. The caller tries to assert compFunc(obj1, obj2).
            // Not comparing out because it depends on whether there is an op running or not.
            assertFunc(obj1.available, obj2.available);
            assertFunc(obj1.totalTickets, obj2.totalTickets);
        }

        /**
         * Verifies that execution control stats from serverStatus match the expected values.
         * Checks algorithm type, prioritization settings, and ticket aggregation stats.
         *
         * The 'expected' object should contain:
         * - usesThroughputProbing: whether throughput probing algorithm is active.
         * - usesPrioritization: whether any form of prioritization is enabled.
         * - deprioritizationGate: the state of the deprioritization gate.
         * - heuristicDeprioritization: whether heuristic deprioritization is enabled.
         * - backgroundTasksDeprioritization: whether background task deprioritization is enabled.
         * - ticketAssertFunc: assertion function (assert.eq or assert.gt) for comparing aggregated
         * ticket stats to normal priority ticket stats.
         */
        function verifyExecutionControlStats(expected) {
            const stats = getExecutionControlStats(mongod);
            assert.eq(expected.usesThroughputProbing, stats.usesThroughputProbing);
            assert.eq(expected.usesPrioritization, stats.usesPrioritization);
            assert.eq(expected.deprioritizationGate, stats.deprioritizationGate);
            assert.eq(expected.heuristicDeprioritization, stats.heuristicDeprioritization);
            assert.eq(
                expected.backgroundTasksDeprioritization,
                stats.backgroundTasksDeprioritization,
            );
            verifyTicketAggregationStats(
                expected.ticketAssertFunc,
                stats.read,
                stats.read.normalPriority,
            );
            verifyTicketAggregationStats(
                expected.ticketAssertFunc,
                stats.write,
                stats.write.normalPriority,
            );
        }

        before(function () {
            replTest = new ReplSetTest({
                nodes: 1,
                nodeOptions: {
                    setParameter: {
                        executionControlConcurrentReadTransactions: kNumReadTickets,
                        executionControlConcurrentReadLowPriorityTransactions: kNumReadTickets,
                        executionControlConcurrentWriteTransactions: kNumWriteTickets,
                        executionControlConcurrentWriteLowPriorityTransactions: kNumWriteTickets,
                    },
                },
            });
            replTest.startSet();
            replTest.initiate();
            mongod = replTest.getPrimary();
            db = mongod.getDB(jsTestName());
        });

        after(function () {
            replTest.stopSet();
        });

        it("should report throughput probing correctly", function () {
            setExecutionControlAlgorithm(mongod, kThroughputProbingAlgorithm);
            setDeprioritizationGate(mongod, false);

            verifyExecutionControlStats({
                usesThroughputProbing: true,
                usesPrioritization: false,
                deprioritizationGate: false,
                heuristicDeprioritization: true,
                backgroundTasksDeprioritization: true,
                ticketAssertFunc: assert.eq,
            });
        });

        it("should report fixed algorithm correctly", function () {
            setExecutionControlAlgorithm(mongod, kFixedConcurrentTransactionsAlgorithm);
            setDeprioritizationGate(mongod, false);

            verifyExecutionControlStats({
                usesThroughputProbing: false,
                usesPrioritization: false,
                deprioritizationGate: false,
                heuristicDeprioritization: true,
                backgroundTasksDeprioritization: true,
                ticketAssertFunc: assert.eq,
            });
        });

        it("should report throughput probing with prioritization correctly", function () {
            setExecutionControlAlgorithm(mongod, kThroughputProbingAlgorithm);
            setDeprioritizationGate(mongod, true);

            verifyExecutionControlStats({
                usesThroughputProbing: true,
                usesPrioritization: true,
                deprioritizationGate: true,
                heuristicDeprioritization: true,
                backgroundTasksDeprioritization: true,
                ticketAssertFunc: assert.gt,
            });
        });

        it("should report fixed algorithm with prioritization correctly", function () {
            setExecutionControlAlgorithm(mongod, kFixedConcurrentTransactionsAlgorithm);
            setDeprioritizationGate(mongod, true);

            verifyExecutionControlStats({
                usesThroughputProbing: false,
                usesPrioritization: true,
                deprioritizationGate: true,
                heuristicDeprioritization: true,
                backgroundTasksDeprioritization: true,
                ticketAssertFunc: assert.gt,
            });
        });

        it("should report heuristic deprioritization disabled correctly", function () {
            setExecutionControlAlgorithm(mongod, kFixedConcurrentTransactionsAlgorithm);
            setDeprioritizationGate(mongod, true);
            setHeuristicDeprioritization(mongod, false);

            verifyExecutionControlStats({
                usesThroughputProbing: false,
                usesPrioritization: true,
                deprioritizationGate: true,
                heuristicDeprioritization: false,
                backgroundTasksDeprioritization: true,
                ticketAssertFunc: assert.gt,
            });
        });

        it("should report background tasks deprioritization disabled correctly", function () {
            setExecutionControlAlgorithm(mongod, kFixedConcurrentTransactionsAlgorithm);
            setDeprioritizationGate(mongod, true);
            setHeuristicDeprioritization(mongod, true);
            setBackgroundTaskDeprioritization(mongod, false);

            verifyExecutionControlStats({
                usesThroughputProbing: false,
                usesPrioritization: true,
                deprioritizationGate: true,
                heuristicDeprioritization: true,
                backgroundTasksDeprioritization: false,
                ticketAssertFunc: assert.gt,
            });
        });

        it("should report both heuristic and background tasks disabled correctly", function () {
            setExecutionControlAlgorithm(mongod, kFixedConcurrentTransactionsAlgorithm);
            setDeprioritizationGate(mongod, true);
            setHeuristicDeprioritization(mongod, false);
            setBackgroundTaskDeprioritization(mongod, false);

            verifyExecutionControlStats({
                usesThroughputProbing: false,
                usesPrioritization: false,
                deprioritizationGate: true,
                heuristicDeprioritization: false,
                backgroundTasksDeprioritization: false,
                ticketAssertFunc: assert.eq,
            });
        });

        it("should report prioritization with throughput probing and only heuristic enabled", function () {
            setExecutionControlAlgorithm(mongod, kThroughputProbingAlgorithm);
            setDeprioritizationGate(mongod, true);
            setHeuristicDeprioritization(mongod, true);
            setBackgroundTaskDeprioritization(mongod, false);

            verifyExecutionControlStats({
                usesThroughputProbing: true,
                usesPrioritization: true,
                deprioritizationGate: true,
                heuristicDeprioritization: true,
                backgroundTasksDeprioritization: false,
                ticketAssertFunc: assert.gt,
            });
        });

        it("should report prioritization with throughput probing and only background tasks enabled", function () {
            setExecutionControlAlgorithm(mongod, kThroughputProbingAlgorithm);
            setDeprioritizationGate(mongod, true);
            setHeuristicDeprioritization(mongod, false);
            setBackgroundTaskDeprioritization(mongod, true);

            verifyExecutionControlStats({
                usesThroughputProbing: true,
                usesPrioritization: true,
                deprioritizationGate: true,
                heuristicDeprioritization: false,
                backgroundTasksDeprioritization: true,
                ticketAssertFunc: assert.gt,
            });
        });

        it("should report no prioritization when gate is open but both flags are disabled", function () {
            setExecutionControlAlgorithm(mongod, kThroughputProbingAlgorithm);
            setDeprioritizationGate(mongod, true);
            setHeuristicDeprioritization(mongod, false);
            setBackgroundTaskDeprioritization(mongod, false);

            verifyExecutionControlStats({
                usesThroughputProbing: true,
                usesPrioritization: false,
                deprioritizationGate: true,
                heuristicDeprioritization: false,
                backgroundTasksDeprioritization: false,
                ticketAssertFunc: assert.eq,
            });
        });
    });

    describe("Deprioritized operation statistics and observability", function () {
        let replTest, mongod, db, coll;
        const kNumOpsThreshold = 5;
        const findComment = "deprioritized_find_test";

        before(function () {
            replTest = new ReplSetTest({
                nodes: 1,
                nodeOptions: {
                    setParameter: {
                        // Force the query to yield frequently to better expose the low-priority
                        // behavior.
                        internalQueryExecYieldIterations: 1,
                        internalQueryExecYieldPeriodMS: 5,
                        executionControlDeprioritizationGate: true,
                        executionControlHeuristicNumAdmissionsDeprioritizeThreshold: 1,
                        logComponentVerbosity: {command: 2},
                    },
                    slowms: 0,
                },
            });
            replTest.startSet();
            replTest.initiate();
            mongod = replTest.getPrimary();
            db = mongod.getDB(jsTestName());
            coll = db.coll;

            insertTestDocuments(coll, 100);
        });

        after(function () {
            replTest.stopSet();
        });

        it("should correctly aggregate stats in serverStatus", function () {
            const beforeStats = getExecutionControlStats(mongod).read;

            // Run a fast, non-yielding query that will remain in the normal priority queue.
            runNonDeprioritizedFind(coll);
            const afterNormalStats = getExecutionControlStats(mongod).read;
            assert.gt(
                afterNormalStats.normalPriority.finishedProcessing,
                beforeStats.normalPriority.finishedProcessing,
            );

            // Run the de-prioritized query to completion.
            runDeprioritizedFind(coll, findComment + "_stats");

            // Check the server status again after the low-priority find has completed.
            const afterLowStats = getExecutionControlStats(mongod).read;

            // Verify low priority stats changes.
            assert.gte(afterLowStats.out, beforeStats.normalPriority.out);
            assert.gte(afterLowStats.available, beforeStats.normalPriority.available);
            assert.gte(afterLowStats.totalTickets, beforeStats.normalPriority.totalTickets);

            // Check the stats aggregate.
            assert.gte(
                afterLowStats.out,
                afterLowStats.normalPriority.out + afterLowStats.lowPriority.out,
            );
            assert.gte(
                afterLowStats.available,
                afterLowStats.normalPriority.available + afterLowStats.lowPriority.available,
            );
            assert.gte(
                afterLowStats.totalTickets,
                afterLowStats.normalPriority.totalTickets + afterLowStats.lowPriority.totalTickets,
            );
        });

        it("should record per-operation queue wait times into the per-queue histograms", function () {
            // A non-deprioritized read acquires a normal-priority ticket and therefore contributes
            // one sample to the normal-priority read queue histogram.
            const beforeNormal = sumQueueWaitTimeHistogram(
                getExecutionControlStats(mongod).read.normalPriority,
            );
            runNonDeprioritizedFind(coll);
            const afterNormal = sumQueueWaitTimeHistogram(
                getExecutionControlStats(mongod).read.normalPriority,
            );
            assert.gt(
                afterNormal,
                beforeNormal,
                "Non-deprioritized read should add a sample to the normal-priority queue histogram",
            );

            // A deprioritized read is routed to the low-priority pool and therefore contributes at
            // least one sample to the low-priority read queue histogram.
            const beforeLow = sumQueueWaitTimeHistogram(
                getExecutionControlStats(mongod).read.lowPriority,
            );
            runDeprioritizedFind(coll, findComment + "_histogram");
            const afterLow = sumQueueWaitTimeHistogram(
                getExecutionControlStats(mongod).read.lowPriority,
            );
            assert.gt(
                afterLow,
                beforeLow,
                "Deprioritized read should add a sample to the low-priority queue histogram",
            );
        });

        it("should report 'priorityLowered: true' in $currentOp while active", function () {
            const currentOpComment = findComment + "_currentop";

            // Hang after the first yield so priorityLowered is set while the find is still active.
            const preYield = configureFailPoint(mongod, "setPreYieldWait", {
                comment: currentOpComment,
            });
            const hangAfterDeprioritize = configureFailPoint(
                mongod,
                "setPreYieldWaitDeferred",
                {},
                {skip: 1},
            );
            const holdFp = holdTicketsAfterAcquisition(mongod, {
                holdTimeMS: kHoldTimeMS,
                comment: currentOpComment,
            });

            const joinShell = startParallelShell(
                funWithArgs(
                    (dbName, collName, comment) => {
                        db.getSiblingDB(dbName)
                            [collName].find()
                            .hint({$natural: 1})
                            .comment(comment)
                            .batchSize(3)
                            .toArray();
                    },
                    db.getName(),
                    coll.getName(),
                    currentOpComment,
                ),
                mongod.port,
            );

            try {
                hangAfterDeprioritize.wait();

                const curOpResult = db.currentOp({
                    "command.comment": currentOpComment,
                    "command.find": {$exists: true},
                    "ns": coll.getFullName(),
                    active: true,
                });
                assert.eq(1, curOpResult.inprog.length, tojson(curOpResult));
                assert.eq(true, curOpResult.inprog[0].priorityLowered, tojson(curOpResult));
            } finally {
                hangAfterDeprioritize.off();
                preYield.off();
                holdFp.off();
                joinShell();
            }
        });

        it("should report 'priorityLowered: true' in the slow query log", function () {
            const slowLogComment = findComment + "_slowlog";
            runDeprioritizedFind(coll, slowLogComment);

            const log = assert.commandWorked(db.adminCommand({getLog: "global"})).log;
            const logLine = findMatchingLogLine(log, {
                msg: "Slow query",
                command: "find",
                comment: slowLogComment,
            });
            assert(
                logLine,
                `Could not find slow query log line for find with comment: ${slowLogComment}`,
            );

            const parsedLog = JSON.parse(logLine);
            assert.eq(
                true,
                parsedLog.attr.priorityLowered,
                "Slow query log should have 'priorityLowered: true': " + logLine,
            );
        });

        it("should totalize deprioritized operations", function () {
            const beforeStats = getTotalDeprioritizationCount(mongod);

            // Verify normal ops don't affect total.
            runNonDeprioritizedFind(coll);
            assert.eq(beforeStats, getTotalDeprioritizationCount(mongod));

            // Verify low priority ops are totalized.
            runDeprioritizedFind(coll, findComment + "_totalization");
            assert.lt(beforeStats, getTotalDeprioritizationCount(mongod));
        });

        it("should report the heuristic threshold", function () {
            setHeuristicDeprioritizationThreshold(mongod, kNumOpsThreshold);
            const stats = getExecutionControlStats(mongod);
            assert(
                stats.hasOwnProperty("heuristicDeprioritizationThreshold"),
                `Missing heuristicDeprioritizationThreshold in execution stats: ` + tojson(stats),
            );
            assert.eq(
                kNumOpsThreshold,
                stats.heuristicDeprioritizationThreshold,
                "Heuristic deprioritization threshold not reported correctly in serverStatus",
            );
        });
    });
    describe("deprioritization reporting in query execution metrics", function () {
        let replTest, mongod, db, coll;
        const findComment = "deprioritized_find_test";

        before(function () {
            replTest = new ReplSetTest({
                nodes: 1,
                nodeOptions: {
                    setParameter: {
                        // Force the query to yield frequently to better expose the low-priority
                        // behavior.
                        internalQueryExecYieldIterations: 1,
                        internalQueryExecYieldPeriodMS: 5,
                        executionControlDeprioritizationGate: true,
                        executionControlHeuristicNumAdmissionsDeprioritizeThreshold: 1,
                        logComponentVerbosity: {command: 2},
                        internalQueryStatsSampleRate: 1,
                        internalQueryStatsWriteCmdSampleRate: 0,
                    },
                    slowms: 0,
                },
            });
            replTest.startSet();
            replTest.initiate();
            mongod = replTest.getPrimary();
            db = mongod.getDB(jsTestName());
            coll = db.coll;

            insertTestDocuments(coll, 100);
        });

        after(function () {
            replTest.stopSet();
        });

        // TODO SERVER-112150: Once all versions support QueryStatsMetricsSubsections feature flag, simply check metrics["queryExec"].
        function verifyQueryStatsMetrics(metrics) {
            let statsObj = metrics.hasOwnProperty("queryExec") ? metrics["queryExec"] : metrics;
            assert.gte(statsObj.totalTimeQueuedMicros.sum, 0);
            assert.gte(statsObj.totalAdmissions.sum, 0);
            assert.gte(statsObj.wasLoadShed.false, 0);
            assert.gte(statsObj.wasDeprioritized.false, 0);
            assert.gte(statsObj.wasMarkedNonDeprioritizable.false, 0);
        }

        it("should report deprioritization in query execution metrics", function () {
            runDeprioritizedFind(coll, findComment + "_totalization");
            const queryStats = getQueryStats(mongod, {collName: coll.getName()});
            assert(
                queryStats.length === 1,
                "Expected to find exactly one query stats entry for '" +
                    coll.getName() +
                    "' " +
                    tojson(queryStats),
            );
            verifyQueryStatsMetrics(queryStats[0].metrics);
        });
    });

    describe("Delinquent operation statistics", function () {
        let replTest, mongod, db, coll;
        const findComment = "delinquent_ops_test";
        // The failpoint will wait for this long before yielding for every iteration.
        const waitPerIterationMs = 200;
        // This is how long we consider an operation as delinquent.
        const delinquentIntervalMs = waitPerIterationMs - 20;

        before(function () {
            // We start the server with a high threshold for delinquency. This is to avoid any
            // internal operations which are considered delinquent from polluting the delinquency
            // counters. This test only focuses on the mechanism by which delinquency is determined
            // and reported, and does not aim to enforce that all (or some fraction) of operations
            // are not delinquent. Also lower the threshold of parameters to generate low priority
            // operations.
            replTest = new ReplSetTest({
                nodes: 1,
                nodeOptions: {
                    setParameter: {
                        executionControlDeprioritizationGate: true,
                        executionControlHeuristicNumAdmissionsDeprioritizeThreshold: 1,
                        internalQueryExecYieldIterations: 1,
                        featureFlagRecordDelinquentMetrics: true,
                        delinquentAcquisitionIntervalMillis: delinquentIntervalMs,
                        overdueInterruptCheckIntervalMillis: delinquentIntervalMs * 100,
                        overdueInterruptCheckSamplingRate: 1.0,
                        internalQueryStatsSampleRate: 1,
                    },
                },
            });
            replTest.startSet();
            replTest.initiate();
            mongod = replTest.getPrimary();
            db = mongod.getDB(jsTestName());
            coll = db.coll;

            insertTestDocuments(coll, 3);
        });

        after(function () {
            replTest.stopSet();
        });

        it("should track delinquent acquisitions for low priority operations", function () {
            const beforeStats = getExecutionControlStats(mongod).read.lowPriority;

            const failPoint = configureFailPoint(mongod, "setPreYieldWait", {
                waitForMillis: waitPerIterationMs,
                comment: findComment,
            });

            runDeprioritizedFind(coll, findComment);
            failPoint.off();

            const afterStats = getExecutionControlStats(mongod).read.lowPriority;
            assert.gt(
                afterStats.totalDelinquentAcquisitions,
                beforeStats.totalDelinquentAcquisitions,
            );
        });
    });

    describe("Non-deprioritizable/deprioritizable operation statistics", function () {
        const dbName = jsTestName();
        const collName = "testcoll";
        const findComment = "deprioritization_test";

        const kNumDocs = 1000;
        const kNumReadTickets = 5;
        const kNumWriteTickets = 5;
        const kQueuedReaders = 20;
        const kBusyTimeMs = 2000;
        const kDefaultReadMaxQueueDepth = 1000000;
        const kHoldTicketsForShedComment = "exhaust_read_tickets_hold";
        const kHoldTicketsForOverloadComment = "exhaust_read_tickets_overload_hold";
        let replTest, mongod, db, coll;

        // Keys for per-acquisition stats (in read/write nonDeprioritizable/deprioritizable).
        const perAcquisitionKeys = [
            "totalTimeProcessingMicros",
            "totalTimeQueuedMicros",
            "totalAdmissions",
            "totalNormalPriorityAdmissions",
            "totalLowPriorityAdmissions",
            "totalDelinquentAcquisitions",
            "totalAcquisitionDelinquencyMillis",
            "maxAcquisitionDelinquencyMillis",
        ];

        // Keys for finalized stats (in top-level nonDeprioritizable/deprioritizable).
        const finalizedStatsKeys = [
            "totalCPUUsageMicros",
            "totalElapsedTimeMicros",
            "totalOpsFinished",
            "totalOpsLoadShed",
            "totalCPUUsageLoadShed",
            "totalElapsedTimeMicrosLoadShed",
            "totalAdmissionsLoadShed",
            "totalQueuedTimeMicrosLoadShed",
        ];

        function assertPerAcquisitionStatsPresent(stats) {
            perAcquisitionKeys.forEach((key) => {
                assert(
                    stats.hasOwnProperty(key),
                    `Missing ${key} in per-acquisition stats: ` + tojson(stats),
                );
            });
        }

        function assertFinalizedStatsPresent(stats) {
            finalizedStatsKeys.forEach((key) => {
                assert(
                    stats.hasOwnProperty(key),
                    `Missing ${key} in finalized stats: ` + tojson(stats),
                );
            });
        }

        function assertExecutionStatsCorrect(executionStats) {
            assert.gte(
                executionStats.read.normalPriority.totalTimeQueuedMicros +
                    executionStats.read.lowPriority.totalTimeQueuedMicros,
                executionStats.read.nonDeprioritizable.totalTimeQueuedMicros +
                    executionStats.read.deprioritizable.totalTimeQueuedMicros,
                "Read totalTimeQueuedMicros mismatch: " + tojson(executionStats),
            );
            assert.gte(
                executionStats.write.normalPriority.totalTimeQueuedMicros +
                    executionStats.write.lowPriority.totalTimeQueuedMicros,
                executionStats.write.nonDeprioritizable.totalTimeQueuedMicros +
                    executionStats.write.deprioritizable.totalTimeQueuedMicros,
                "Write totalTimeQueuedMicros mismatch: " + tojson(executionStats),
            );
            assert.gte(
                executionStats.write.normalPriority.totalDelinquentAcquisitions +
                    executionStats.write.lowPriority.totalDelinquentAcquisitions,
                executionStats.write.nonDeprioritizable.totalDelinquentAcquisitions +
                    executionStats.write.deprioritizable.totalDelinquentAcquisitions,
                "Write totalDelinquentAcquisitions mismatch: " + tojson(executionStats),
            );
            assert.gte(
                executionStats.write.normalPriority.totalAcquisitionDelinquencyMillis +
                    executionStats.write.lowPriority.totalAcquisitionDelinquencyMillis,
                executionStats.write.nonDeprioritizable.totalAcquisitionDelinquencyMillis +
                    executionStats.write.deprioritizable.totalAcquisitionDelinquencyMillis,
                "Write totalAcquisitionDelinquencyMillis mismatch: " + tojson(executionStats),
            );

            // Verify that totalAdmissions equals the sum of per-priority counters.
            const verifyAndGetTotalAdmissions = (bucket, name) => {
                const sumOfPriorities =
                    bucket.totalNormalPriorityAdmissions + bucket.totalLowPriorityAdmissions;
                assert.eq(
                    bucket.totalAdmissions,
                    sumOfPriorities,
                    name +
                        " totalAdmissions should equal sum of per-priority counters: " +
                        tojson(bucket),
                );
                return sumOfPriorities;
            };

            verifyAndGetTotalAdmissions(
                executionStats.read.nonDeprioritizable,
                "read.nonDeprioritizable",
            );
            verifyAndGetTotalAdmissions(
                executionStats.read.deprioritizable,
                "read.deprioritizable",
            );
            verifyAndGetTotalAdmissions(
                executionStats.write.nonDeprioritizable,
                "write.nonDeprioritizable",
            );
            verifyAndGetTotalAdmissions(
                executionStats.write.deprioritizable,
                "write.deprioritizable",
            );

            assert.gte(
                executionStats.read.normalPriority.startedProcessing +
                    executionStats.read.lowPriority.startedProcessing +
                    executionStats.read.exempt.startedProcessing,
                executionStats.read.deprioritizable.totalAdmissions +
                    executionStats.read.nonDeprioritizable.totalAdmissions,
                "Read startedProcessing mismatch: " + tojson(executionStats),
            );
            assert.gte(
                executionStats.write.normalPriority.startedProcessing +
                    executionStats.write.lowPriority.startedProcessing +
                    executionStats.write.exempt.startedProcessing,
                executionStats.write.deprioritizable.totalAdmissions +
                    executionStats.write.nonDeprioritizable.totalAdmissions,
                "Write startedProcessing mismatch: " + tojson(executionStats),
            );
        }

        function getAggregatedLoadShedStats(executionStats) {
            return {
                totalOpsLoadShed:
                    executionStats.nonDeprioritizable.totalOpsLoadShed +
                    executionStats.deprioritizable.totalOpsLoadShed,
                totalElapsedTimeMicrosLoadShed:
                    executionStats.nonDeprioritizable.totalElapsedTimeMicrosLoadShed +
                    executionStats.deprioritizable.totalElapsedTimeMicrosLoadShed,
            };
        }

        function assertExecutionShedStatsCorrect(executionStats, beforeStats) {
            const after = getAggregatedLoadShedStats(executionStats);
            const before = getAggregatedLoadShedStats(beforeStats);
            assert.gt(
                after.totalOpsLoadShed,
                before.totalOpsLoadShed,
                "totalOpsLoadShed mismatch: before=" + tojson(before) + " after=" + tojson(after),
            );
            assert.gt(
                after.totalElapsedTimeMicrosLoadShed,
                before.totalElapsedTimeMicrosLoadShed,
                "totalElapsedTimeMicrosLoadShed mismatch: before=" +
                    tojson(before) +
                    " after=" +
                    tojson(after),
            );
        }

        function sumReadAddedToQueue(executionStats) {
            return (
                executionStats.read.normalPriority.addedToQueue +
                executionStats.read.lowPriority.addedToQueue
            );
        }

        function assertReadOverloadObserved(beforeStats, afterStats) {
            assert.gt(
                sumReadAddedToQueue(afterStats),
                sumReadAddedToQueue(beforeStats),
                "Expected overload to enqueue read operations: before=" +
                    tojson(beforeStats.read) +
                    " after=" +
                    tojson(afterStats.read),
            );
        }

        function runConcurrentCountReaders() {
            const threads = [];
            jsTestLog("Starting " + kQueuedReaders + " readers for " + kBusyTimeMs + " ms");
            for (let i = 0; i < kQueuedReaders; i++) {
                threads.push(
                    new Thread(
                        (host, dbName, collName, kBusyTimeMs) => {
                            let mongo = new Mongo(host);
                            mongo.setSecondaryOk();
                            let db = mongo.getDB(dbName);
                            let startTime = Date.now();
                            do {
                                try {
                                    db[collName].aggregate([{"$count": "x"}]);
                                } catch (e) {
                                    if (e.code == ErrorCodes.AdmissionQueueOverflow) {
                                        continue;
                                    }
                                    throw e;
                                }
                            } while (Date.now() - startTime < kBusyTimeMs);
                        },
                        mongod.host,
                        dbName,
                        collName,
                        kBusyTimeMs,
                    ),
                );
            }
            threads.forEach((thread) => thread.start());
            jsTestLog("Waiting for " + kQueuedReaders + " readers to finish");
            threads.forEach((thread) => thread.join());
        }

        function holdAllReadTickets(holdComment) {
            const priorFrameworkControl = assert.commandWorked(
                mongod.adminCommand({getParameter: 1, internalQueryFrameworkControl: 1}),
            ).internalQueryFrameworkControl;
            assert.commandWorked(
                mongod.adminCommand({
                    setParameter: 1,
                    internalQueryFrameworkControl: "forceClassicEngine",
                }),
            );
            const preYield = configureFailPoint(mongod, "setPreYieldWait", {comment: holdComment});
            const holdFailPoint = configureFailPoint(
                mongod,
                "setPreYieldWaitDeferred",
                {},
                {skip: 0},
            );
            const holdJoinShells = [];
            for (let i = 0; i < kNumReadTickets; i++) {
                holdJoinShells.push(
                    startParallelShell(
                        funWithArgs(
                            (dbName, collName, comment) => {
                                db.getSiblingDB(dbName)
                                    [collName].find()
                                    .hint({$natural: 1})
                                    .comment(comment)
                                    .batchSize(3)
                                    .limit(3)
                                    .toArray();
                            },
                            dbName,
                            collName,
                            holdComment,
                        ),
                        mongod.port,
                    ),
                );
            }
            const holdState = {priorFrameworkControl, preYield, holdFailPoint, holdJoinShells};
            try {
                holdFailPoint.wait({timesEntered: kNumReadTickets});
            } catch (e) {
                releaseHeldReadTickets(holdState);
                throw e;
            }
            return holdState;
        }

        function releaseHeldReadTickets(holdState) {
            if (!holdState) {
                return;
            }
            holdState.holdFailPoint.off();
            holdState.preYield.off();
            assert.commandWorked(
                mongod.adminCommand({
                    setParameter: 1,
                    internalQueryFrameworkControl: holdState.priorFrameworkControl,
                }),
            );
            holdState.holdJoinShells.forEach((joinShell) => joinShell());
        }

        function exhaustReadTicketsForLimitedTime({forceLoadShedding = false} = {}) {
            const holdComment = forceLoadShedding
                ? kHoldTicketsForShedComment
                : kHoldTicketsForOverloadComment;
            let holdState;
            const challengerJoinShells = [];

            try {
                holdState = holdAllReadTickets(holdComment);

                if (forceLoadShedding) {
                    setExecutionControlReadMaxQueueDepth(mongod, 0);
                    setExecutionControlReadLowPriorityMaxQueueDepth(mongod, 0);
                    runConcurrentCountReaders();
                } else {
                    // Deterministic queue observation: extra readers must wait while tickets are held.
                    const baselineAdded = sumReadAddedToQueue(db.serverStatus().queues.execution);
                    const kChallengers = kNumReadTickets + 1;
                    jsTestLog(
                        "Starting " +
                            kChallengers +
                            " challenger reads while all read tickets are held",
                    );
                    for (let i = 0; i < kChallengers; i++) {
                        challengerJoinShells.push(
                            startParallelShell(
                                funWithArgs(
                                    (dbName, collName) => {
                                        db.getSiblingDB(dbName)
                                            [collName].find()
                                            .hint({$natural: 1})
                                            .batchSize(1)
                                            .limit(1)
                                            .toArray();
                                    },
                                    dbName,
                                    collName,
                                ),
                                mongod.port,
                            ),
                        );
                    }
                    assert.soon(function () {
                        const execution = db.serverStatus().queues.execution;
                        return (
                            execution.read.normalPriority.queueLength > 0 ||
                            sumReadAddedToQueue(execution) > baselineAdded
                        );
                    }, "expected read operations to queue while all read tickets are held");
                }
            } finally {
                if (forceLoadShedding) {
                    setExecutionControlReadMaxQueueDepth(mongod, kDefaultReadMaxQueueDepth);
                    setExecutionControlReadLowPriorityMaxQueueDepth(
                        mongod,
                        kDefaultReadMaxQueueDepth,
                    );
                }
                releaseHeldReadTickets(holdState);
                challengerJoinShells.forEach((joinShell) => joinShell());
            }

            // Original overload coverage: concurrent $count turnover against the small ticket pool.
            if (!forceLoadShedding) {
                runConcurrentCountReaders();
            }
        }

        before(function () {
            // We start the server with a low number of read and write tickets to make sure we eventually run out of available tickets.
            replTest = new ReplSetTest({
                nodes: 1,
                nodeOptions: {
                    setParameter: {
                        executionControlConcurrentReadTransactions: kNumReadTickets,
                        executionControlConcurrentWriteTransactions: kNumWriteTickets,
                        executionControlConcurrentReadLowPriorityTransactions: kNumReadTickets,
                        executionControlConcurrentWriteLowPriorityTransactions: kNumWriteTickets,
                        // Make yielding more common.
                        internalQueryExecYieldPeriodMS: 1,
                        internalQueryExecYieldIterations: 1,
                    },
                },
            });
            replTest.startSet();
            replTest.initiate();
            mongod = replTest.getPrimary();
            db = mongod.getDB(dbName);
            coll = db[collName];
        });

        after(function () {
            replTest.stopSet();
        });

        it("should report nonDeprioritizable/deprioritizable stats in serverStatus", function () {
            insertTestDocuments(coll, kNumDocs);

            let executionStats = db.serverStatus().queues.execution;

            // Check top-level nonDeprioritizable/deprioritizable finalized stats.
            assert(
                executionStats.hasOwnProperty("nonDeprioritizable"),
                "Missing top-level nonDeprioritizable stats: " + tojson(executionStats),
            );
            assertFinalizedStatsPresent(executionStats.nonDeprioritizable);
            assert(
                executionStats.hasOwnProperty("deprioritizable"),
                "Missing top-level deprioritizable stats: " + tojson(executionStats),
            );
            assertFinalizedStatsPresent(executionStats.deprioritizable);

            // Check per-acquisition stats in read nonDeprioritizable/deprioritizable.
            assert(
                executionStats.read.hasOwnProperty("nonDeprioritizable"),
                "Missing read nonDeprioritizable stats: " + tojson(executionStats.read),
            );
            assertPerAcquisitionStatsPresent(executionStats.read.nonDeprioritizable);
            assert(
                executionStats.read.hasOwnProperty("deprioritizable"),
                "Missing read deprioritizable stats: " + tojson(executionStats.read),
            );
            assertPerAcquisitionStatsPresent(executionStats.read.deprioritizable);

            // Check per-acquisition stats in write nonDeprioritizable/deprioritizable.
            assert(
                executionStats.write.hasOwnProperty("nonDeprioritizable"),
                "Missing write nonDeprioritizable stats: " + tojson(executionStats.write),
            );
            assertPerAcquisitionStatsPresent(executionStats.write.nonDeprioritizable);
            assert(
                executionStats.write.hasOwnProperty("deprioritizable"),
                "Missing write deprioritizable stats: " + tojson(executionStats.write),
            );
            assertPerAcquisitionStatsPresent(executionStats.write.deprioritizable);
        });

        it("should increment nonDeprioritizable stats for a single read", function () {
            const beforeStats = getExecutionControlStats(mongod).nonDeprioritizable;
            coll.find({_id: 1}).toArray();
            const afterStats = getExecutionControlStats(mongod).nonDeprioritizable;
            assert.gt(afterStats.totalOpsFinished, beforeStats.totalOpsFinished);
        });

        it("should increment nonDeprioritizable stats for a single write", function () {
            const beforeStats = getExecutionControlStats(mongod).nonDeprioritizable;
            coll.insertOne({x: 1});
            const afterStats = getExecutionControlStats(mongod).nonDeprioritizable;
            assert.gt(afterStats.totalOpsFinished, beforeStats.totalOpsFinished);
        });

        it("should increment deprioritizable stats for a deprioritizable read", function () {
            const beforeStats = getExecutionControlStats(mongod).deprioritizable;
            runDeprioritizedFind(coll, findComment);
            const afterStats = getExecutionControlStats(mongod).deprioritizable;
            assert.gt(afterStats.totalOpsFinished, beforeStats.totalOpsFinished);
        });

        it("should report admissions histogram in serverStatus", function () {
            let executionStats = db.serverStatus().queues.execution;
            assert(
                executionStats.hasOwnProperty("admissions"),
                "Missing admissions histogram: " + tojson(executionStats),
            );

            const histogram = executionStats.admissions;
            const expectedBuckets = [
                "1-2",
                "3-4",
                "5-8",
                "9-16",
                "17-32",
                "33-64",
                "65-128",
                "129-256",
                "257-512",
                "513-1024",
                "1025+",
            ];
            for (const bucket of expectedBuckets) {
                assert(
                    histogram.hasOwnProperty(bucket),
                    `Missing histogram bucket ${bucket}: ` + tojson(histogram),
                );
            }
        });

        it("should report per-queue wait time histograms in serverStatus", function () {
            const executionStats = db.serverStatus().queues.execution;
            ["read", "write"].forEach((opType) => {
                ["normalPriority", "lowPriority"].forEach((priority) => {
                    assertQueueWaitTimeHistogramSchema(
                        executionStats[opType][priority],
                        `${opType}.${priority}`,
                    );
                });
            });
        });

        function configureExecutionControlState(enableDeprioritization) {
            setExecutionControlAlgorithm(mongod, kFixedConcurrentTransactionsAlgorithm);

            setDeprioritizationGate(mongod, enableDeprioritization);

            // Shed tests set queue depth to 0 in exhaustReadTicketsForLimitedTime after read tickets
            // are held so holder shells are not shed before setPreYieldWaitDeferred.
            setExecutionControlReadMaxQueueDepth(mongod, kDefaultReadMaxQueueDepth);
            setExecutionControlReadLowPriorityMaxQueueDepth(mongod, kDefaultReadMaxQueueDepth);
        }

        it("Check that nonDeprioritizable/deprioritizable stats are correct without deprioritization", function () {
            configureExecutionControlState(false /*deprioritization*/);
            const beforeStats = db.serverStatus().queues.execution;
            exhaustReadTicketsForLimitedTime();
            const afterStats = db.serverStatus().queues.execution;
            assertReadOverloadObserved(beforeStats, afterStats);
            assertExecutionStatsCorrect(afterStats);
        });
        it("Check that nonDeprioritizable/deprioritizable stats are correct with deprioritization", function () {
            configureExecutionControlState(true /*deprioritization*/);
            const beforeStats = db.serverStatus().queues.execution;
            exhaustReadTicketsForLimitedTime();
            const afterStats = db.serverStatus().queues.execution;
            assertReadOverloadObserved(beforeStats, afterStats);
            assertExecutionStatsCorrect(afterStats);
        });
        it("Checks the shed operations are counted in the stats without deprioritization", function () {
            configureExecutionControlState(false /*deprioritization*/);
            const beforeStats = db.serverStatus().queues.execution;
            exhaustReadTicketsForLimitedTime({forceLoadShedding: true});
            // Queue depth is 0, so these ops are shed rather than queued; do not require queued time.
            assertExecutionShedStatsCorrect(db.serverStatus().queues.execution, beforeStats);
        });
        it("Checks the shed operations are counted in the stats with deprioritization", function () {
            configureExecutionControlState(true /*deprioritization*/);
            const beforeStats = db.serverStatus().queues.execution;
            exhaustReadTicketsForLimitedTime({forceLoadShedding: true});
            // Queue depth is 0, so these ops are shed rather than queued; do not require queued time.
            assertExecutionShedStatsCorrect(db.serverStatus().queues.execution, beforeStats);
        });
    });
});
