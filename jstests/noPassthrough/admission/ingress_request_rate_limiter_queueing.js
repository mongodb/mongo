/**
 * Tests for the ingressRequestAdmissionMaxQueueDepth server parameter and end-to-end queuing
 * behavior of the ingress request rate limiter.
 *
 * @tags: [requires_fcv_80]
 */

import {
    AdmissionQueue,
    getOperationsInQueue,
    waitForOperationToEnterQueue,
    waitForOperationToLeaveQueue,
} from "jstests/libs/admission/queues.js";
import {findMatchingLogLine} from "jstests/libs/log.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {
    getRateLimiterStats,
    kSlowestRefreshRateSecs,
    makeAuthConn,
    measureQueueStats,
    runTestReplSet,
    runTestSharded,
    runTestStandalone,
    withForcedQueueing,
    withRateLimitingDisabled,
} from "jstests/noPassthrough/admission/libs/ingress_request_rate_limiter_helper.js";

// The test intentionally sets an extremely slow admission rate, so a queued find can otherwise
// wait for a very long time. Capping the amount of time a queued find can wait prevents the test
// from hanging indefinitely if the killAllSessions command fails. Keep this timeout conservatively
// high for slower TSAN/debug builds.
const kQueuedFindMaxTimeMS = 30000;

const kBurstOneSecs = Math.round(1.0 / kSlowestRefreshRateSecs);
const kSlowRateBurstOneParams = {
    ingressRequestAdmissionBurstCapacitySecs: kBurstOneSecs,
    ingressRequestRateLimiterEnabled: true,
};

/** Configures the rate limiter at the slow rate, with the bucket holding exactly one token. */
function forceSlowRateBurstOne(exemptConn, {maxQueueDepth} = {}) {
    configureRateLimiter(exemptConn, {
        ratePerSec: kSlowestRefreshRateSecs,
        burstSizeTokens: 1,
        maxQueueDepth,
    });
}

/** Enables the fractional-rate failpoint override for deterministic slow-rate queuing. */
function enableFractionalRateOverride(exemptConn, rate) {
    assert.commandWorked(
        exemptConn.adminCommand({
            configureFailPoint: "ingressRequestRateLimiterFractionalRateOverride",
            mode: "alwaysOn",
            data: {rate},
        }),
    );
}

/** Disables the fractional-rate failpoint override to use the configured server rate. */
function disableFractionalRateOverride(exemptConn) {
    assert.commandWorked(
        exemptConn.adminCommand({
            configureFailPoint: "ingressRequestRateLimiterFractionalRateOverride",
            mode: "off",
        }),
    );
}

// Floating-point slack so that the server's computation of bucket capacity can't round
// to just below `tokens`.
const kBurstEpsilon = 1e-9;

/**
 * Applies `ratePerSec` and `burstSize` to the IRRL through the fractional-rate failpoint override.
 */
function applyRateParameters(exemptConn, ratePerSec, burstSize, extraParams = {}) {
    enableFractionalRateOverride(exemptConn, ratePerSec);
    assert.commandWorked(
        exemptConn.adminCommand({
            setParameter: 1,
            ingressRequestRateLimiterEnabled: true,
            ingressRequestAdmissionBurstCapacitySecs:
                (burstSize / ratePerSec) * (1 + kBurstEpsilon),
            ...extraParams,
        }),
    );
}

/**
 * Configures the IRRL with the specified parameters.
 * Waits until the underlying token bucket is fully refilled before returning.
 */
function configureRateLimiter(exemptConn, {ratePerSec, burstSizeTokens, maxQueueDepth}) {
    assert.gte(burstSizeTokens, 1);

    // Set a rate that will fill the burst size in 1ms.
    applyRateParameters(exemptConn, burstSizeTokens * 1000, burstSizeTokens);
    assert.soon(
        () =>
            getRateLimiterStats(exemptConn).totalAvailableTokens >=
            burstSizeTokens * (1 - kBurstEpsilon),
        "timed out filling the IRRL bucket",
    );

    const extraParams = {};
    if (maxQueueDepth !== undefined) {
        extraParams.ingressRequestAdmissionMaxQueueDepth = maxQueueDepth;
    }
    applyRateParameters(exemptConn, ratePerSec, burstSizeTokens, extraParams);
}

function getQueuedOpsWithComment(exemptConn, comment) {
    return getOperationsInQueue(exemptConn.getDB("admin"), comment, AdmissionQueue.IngressRequest);
}

function countQueuedOpsWithComment(exemptConn, comment) {
    return getQueuedOpsWithComment(exemptConn, comment).length;
}

function waitForQueuedOp(exemptConn, comment) {
    return waitForOperationToEnterQueue(
        exemptConn.getDB("admin"),
        comment,
        AdmissionQueue.IngressRequest,
    );
}

/** Kills all queued ops and waits for the ingress queue to fully drain. */
function killQueuedOpsAndWaitForDrain(exemptConn, beforeStats) {
    assert.soonRetryOnNetworkErrors(
        () => {
            assert.commandWorked(exemptConn.adminCommand({killAllSessions: []}));
            // Also kill any no-lsid ops stuck in the rate limiter on the local node (e.g.
            // endSessions commands issued by the JS GC finalizer). These ops have no lsid so
            // killAllSessions cannot reach them, and they sleep indefinitely at the slow rate.
            const localOps = exemptConn
                .getDB("admin")
                .aggregate([{$currentOp: {allUsers: true, localOps: true}}])
                .toArray();
            for (const op of localOps) {
                if (!op.lsid && op.opid && op.command && op.command.endSessions) {
                    exemptConn.adminCommand({killOp: 1, op: op.opid});
                }
            }
            const stats = getRateLimiterStats(exemptConn);
            return (
                stats.addedToQueue - beforeStats.addedToQueue ===
                stats.removedFromQueue - beforeStats.removedFromQueue
            );
        },
        "timed out waiting for queued ingress requests to drain after killAllSessions",
        30000,
        200,
    );
}

function testCurrentOpAndServerStatusReportIngressQueue(conn, exemptConn) {
    forceSlowRateBurstOne(exemptConn, {maxQueueDepth: 5});

    const before = getRateLimiterStats(exemptConn);
    const beforeServerStatus = exemptConn.getDB("admin").serverStatus();
    const beforeQueuesIngress = beforeServerStatus.queues
        ? beforeServerStatus.queues.ingress
        : undefined;

    const kComment = "testCurrentOpAndServerStatusReportIngressQueue";
    const t = new Thread(
        async function (host, maxTimeMS, comment) {
            const {makeAuthConn} = await import(
                "jstests/noPassthrough/admission/libs/ingress_request_rate_limiter_helper.js"
            );
            const c = makeAuthConn(host);
            return c.getDB("test").runCommand({find: "col", filter: {}, maxTimeMS, comment});
        },
        conn.host,
        kQueuedFindMaxTimeMS,
        kComment,
    );

    withForcedQueueing(exemptConn, () => {
        // While hangInRateLimiter is active, the thread's find is guaranteed to take the queueing
        // path so we can deterministically observe it in $currentOp and in serverStatus.
        t.start();

        // (1) $currentOp must surface the queued op as being in the IRRL queue and report
        // operation-level queue-time stats under that queue.
        const queuedOp = waitForQueuedOp(exemptConn, kComment);
        assert.eq(
            queuedOp.currentQueue.name,
            AdmissionQueue.IngressRequest,
            "queued op should report '" + AdmissionQueue.IngressRequest + "' as currentQueue.name",
            {
                op: queuedOp,
            },
        );
        assert(
            queuedOp.queues && queuedOp.queues[AdmissionQueue.IngressRequest],
            "queued op should include queues." + AdmissionQueue.IngressRequest + " metrics",
            {
                op: queuedOp,
            },
        );
        assert.gte(
            queuedOp.queues[AdmissionQueue.IngressRequest].totalTimeQueuedMicros,
            queuedOp.currentQueue.timeQueuedMicros,
            "queues." +
                AdmissionQueue.IngressRequest +
                ".totalTimeQueuedMicros should include at least currentQueue.timeQueuedMicros",
            {op: queuedOp},
        );

        // Queue time should be observed as progressing while the op remains queued.
        const initialQueuedMicros = queuedOp.currentQueue.timeQueuedMicros;
        assert.soonRetryOnNetworkErrors(
            () => {
                const ops = getQueuedOpsWithComment(exemptConn, kComment);
                if (ops.length === 0) {
                    return false;
                }
                return ops[0].currentQueue.timeQueuedMicros > initialQueuedMicros;
            },
            "expected queued op currentQueue.timeQueuedMicros to increase while queued",
            30000,
            200,
        );

        // (2) serverStatus.network.ingressRequestRateLimiter should reflect non-regressed general
        // queueing counters for IRRL.
        const after = getRateLimiterStats(exemptConn);
        assert.gte(
            after.addedToQueue - before.addedToQueue,
            1,
            "serverStatus should report the queued request via ingressRequestRateLimiter.addedToQueue",
            {before, after},
        );
        assert.gte(
            after.attemptedAdmissions - before.attemptedAdmissions,
            1,
            "expected at least one attempted admission for the queued request",
            {before, after},
        );
        assert.gte(
            after.attemptedAdmissions - before.attemptedAdmissions,
            after.addedToQueue - before.addedToQueue,
            "attempted admissions should be at least the number of queued admissions",
            {before, after},
        );
        assert.eq(
            after.rejectedAdmissions - before.rejectedAdmissions,
            0,
            "queued request should not be rejected while maxQueueDepth has headroom",
            {before, after},
        );

        // (3) serverStatus.queues.ingress should keep exposing ingress queue stats fields. This
        // section belongs to the IngressAdmissionController's ticket holder, not to the IRRL, so it
        // is only checked for shape and monotonicity here.
        const statusWithQueuedOp = exemptConn.getDB("admin").serverStatus();

        const queuesIngress = statusWithQueuedOp.queues
            ? statusWithQueuedOp.queues.ingress
            : undefined;
        assert.neq(queuesIngress, undefined, "expected serverStatus.queues.ingress", {
            queues: statusWithQueuedOp.queues,
        });
        assert(
            queuesIngress.normalPriority,
            "serverStatus.queues.ingress should include normalPriority stats",
            {
                queuesIngress,
            },
        );
        const normalPriorityStats = queuesIngress.normalPriority;

        assert.neq(beforeQueuesIngress, undefined, "expected baseline serverStatus.queues.ingress");
        assert(
            beforeQueuesIngress.normalPriority,
            "expected baseline serverStatus.queues.ingress.normalPriority",
            {
                beforeQueuesIngress,
            },
        );
        assert(
            normalPriorityStats.hasOwnProperty("totalTimeQueuedMicros"),
            "expected serverStatus.queues.ingress.normalPriority.totalTimeQueuedMicros",
            {normalPriorityStats},
        );
        assert(
            beforeQueuesIngress.normalPriority.hasOwnProperty("totalTimeQueuedMicros"),
            "expected baseline serverStatus.queues.ingress.normalPriority.totalTimeQueuedMicros",
            {beforeQueuesIngress},
        );
        assert.gte(
            normalPriorityStats.totalTimeQueuedMicros,
            beforeQueuesIngress.normalPriority.totalTimeQueuedMicros,
            "expected non-decreasing serverStatus.queues.ingress.normalPriority.totalTimeQueuedMicros",
            {beforeQueuesIngress, queuesIngress},
        );
    });

    withRateLimitingDisabled(exemptConn, () => {
        killQueuedOpsAndWaitForDrain(exemptConn, before);
        t.join();
    });

    // Post-drain invariant: queued requests have matching add/remove accounting.
    const drained = getRateLimiterStats(exemptConn);
    assert.eq(
        drained.addedToQueue - before.addedToQueue,
        drained.removedFromQueue - before.removedFromQueue,
        "expected queued requests to be fully removed after cleanup",
        {before, drained},
    );
}

// ---------------------------------------------------------------------------
// Test: ingressRequestAdmissionMaxQueueDepth parameter validation
// ---------------------------------------------------------------------------
function testMaxQueueDepthParameterValidation(conn, exemptConn) {
    assert.commandFailedWithCode(
        exemptConn.adminCommand({setParameter: 1, ingressRequestAdmissionMaxQueueDepth: -1}),
        ErrorCodes.BadValue,
        "negative queue depth should be rejected",
    );

    assert.commandWorked(
        exemptConn.adminCommand({setParameter: 1, ingressRequestAdmissionMaxQueueDepth: 0}),
        "zero queue depth (disabled) should be accepted",
    );

    assert.commandWorked(
        exemptConn.adminCommand({setParameter: 1, ingressRequestAdmissionMaxQueueDepth: 100}),
        "positive queue depth should be accepted",
    );
}

// ---------------------------------------------------------------------------
// Test: With maxQueueDepth = 0 (default), excess requests are rejected immediately and
//       addedToQueue stays zero.
// ---------------------------------------------------------------------------
function testQueueDisabledRejectsImmediately(conn, exemptConn) {
    forceSlowRateBurstOne(exemptConn, {maxQueueDepth: 0});

    // Connection setup happens while the client is unauthenticated and is therefore exempt
    // from the rate limiter, so the multi-command auth handshake completes even with burst=1.
    const conn2 = makeAuthConn(conn.host);
    // Consume the single burst token.
    assert.commandWorked(conn2.getDB("test").runCommand({find: "col", filter: {}}));

    const statsDelta = measureQueueStats(exemptConn, () => {
        assert.commandFailedWithCode(
            conn2.getDB("test").runCommand({find: "col", filter: {}}),
            ErrorCodes.IngressRequestRateLimitExceeded,
            "request should be rejected when queue is disabled",
        );
    });
    assert.eq(
        statsDelta.addedToQueue,
        0,
        "no requests should enter the queue when maxQueueDepth=0",
    );
    assert.gte(statsDelta.rejectedAdmissions, 1, "rejected count should increment");
}

// ---------------------------------------------------------------------------
// Test: Concurrent requests that exceed burst capacity queue and eventually succeed.
//       Verifies addedToQueue and removedFromQueue metrics are consistent.
//
// Uses a moderate rate so queued leases drain quickly and threads can complete
// without being killed.
// ---------------------------------------------------------------------------
function testConcurrentRequestsQueueAndSucceed(conn, exemptConn) {
    // 10 req/sec with burst=1: 5 concurrent threads each making findOne requests will reliably end
    // up queuing.
    configureRateLimiter(exemptConn, {ratePerSec: 10, burstSizeTokens: 1, maxQueueDepth: 20});

    const numThreads = 5;
    const threads = [];
    for (let i = 0; i < numThreads; i++) {
        const t = new Thread(async function (host) {
            const {makeAuthConn} = await import(
                "jstests/noPassthrough/admission/libs/ingress_request_rate_limiter_helper.js"
            );
            const authConn = makeAuthConn(host);
            assert.commandWorked(authConn.getDB("test").runCommand({find: "col", filter: {}}));
        }, conn.host);
        threads.push(t);
    }

    const statsDelta = measureQueueStats(exemptConn, () => {
        for (const t of threads) {
            t.start();
        }
        for (const t of threads) {
            t.join();
        }
    });
    const queued = statsDelta.addedToQueue;
    const dequeued = statsDelta.removedFromQueue;

    assert.gte(queued, 1, "at least some requests should have queued");
    assert.eq(queued, dequeued, "every queued request should have been dequeued on success");
    assert.eq(statsDelta.interruptedInQueue, 0, "no requests should have been interrupted");
}

// ---------------------------------------------------------------------------
// Test: When the queue is at capacity, requests beyond the limit are rejected.
// ---------------------------------------------------------------------------
function testQueueAtCapacityRejectsExcess(conn, exemptConn) {
    forceSlowRateBurstOne(exemptConn, {maxQueueDepth: 2});

    const before = getRateLimiterStats(exemptConn);

    const kComment = "testQueueAtCapacityRejectsExcess";
    const numThreads = 5;
    const threads = [];
    for (let i = 0; i < numThreads; i++) {
        const t = new Thread(
            async function (host, maxTimeMS, comment) {
                const {makeAuthConn} = await import(
                    "jstests/noPassthrough/admission/libs/ingress_request_rate_limiter_helper.js"
                );
                const authConn = makeAuthConn(host);
                const res = authConn
                    .getDB("test")
                    .runCommand({find: "col", filter: {}, maxTimeMS, comment});
                if (!res.ok) {
                    // Requests rejected at queue capacity get IngressRequestRateLimitExceeded;
                    // requests that queued and were then killed (by the end of test drain) get
                    // Interrupted.
                    assert.commandFailedWithCode(
                        res,
                        [ErrorCodes.IngressRequestRateLimitExceeded, ErrorCodes.Interrupted],
                        "request should be rejected when queue is at capacity, or interrupted at test cleanup",
                    );
                }

                return res;
            },
            conn.host,
            kQueuedFindMaxTimeMS,
            kComment,
        );
        threads.push(t);
    }

    withForcedQueueing(exemptConn, () => {
        // hangInRateLimiter forces every admit attempt through the queueing path; with
        // maxQueueDepth=2, the first two attempts enqueue and the next three hit the
        // queue-full check in RateLimiter::_impl->enqueue() and get IngressRequestRateLimitExceeded.
        for (const t of threads) {
            t.start();
        }

        // Wait until exactly maxQueueDepth of our ops are queued and the rest have been rejected.
        assert.soonRetryOnNetworkErrors(
            () => {
                const numQueuedOps = countQueuedOpsWithComment(exemptConn, kComment);
                const s = getRateLimiterStats(exemptConn);
                return numQueuedOps == 2 && s.rejectedAdmissions - before.rejectedAdmissions >= 3;
            },
            "expected queue to fill and excess requests to be rejected",
            30000,
            200,
        );

        const after = getRateLimiterStats(exemptConn);
        assert.lte(
            after.addedToQueue - before.addedToQueue,
            2,
            "at most maxQueueDepth requests should have been enqueued",
        );
        assert.gte(
            after.rejectedAdmissions - before.rejectedAdmissions,
            1,
            "at least one request should be rejected when the queue is full",
        );
    });

    withRateLimitingDisabled(exemptConn, () => {
        killQueuedOpsAndWaitForDrain(exemptConn, before);
        for (const t of threads) {
            t.join();
        }
    });
}

// ---------------------------------------------------------------------------
// Test: Requests interrupted while waiting in the queue increment interruptedInQueue.
// ---------------------------------------------------------------------------
function testInterruptedQueuedRequestsIncrementCounter(conn, exemptConn) {
    forceSlowRateBurstOne(exemptConn, {maxQueueDepth: 10});

    const before = getRateLimiterStats(exemptConn);

    const kComment = "testInterruptedQueuedRequestsIncrementCounter";
    const numThreads = 3;
    const threads = [];
    for (let i = 0; i < numThreads; i++) {
        const t = new Thread(
            async function (host, maxTimeMS, comment) {
                const {makeAuthConn} = await import(
                    "jstests/noPassthrough/admission/libs/ingress_request_rate_limiter_helper.js"
                );
                const c = makeAuthConn(host);
                // This command will queue; we expect it to be killed.
                return c.getDB("test").runCommand({find: "col", filter: {}, maxTimeMS, comment});
            },
            conn.host,
            kQueuedFindMaxTimeMS,
            kComment,
        );
        threads.push(t);
    }

    withForcedQueueing(exemptConn, () => {
        for (const t of threads) {
            t.start();
        }

        // Wait until all threads have a request visible in currentOp before killing, so that each
        // one is counted in interruptedInQueue.
        assert.soonRetryOnNetworkErrors(
            () => countQueuedOpsWithComment(exemptConn, kComment) >= numThreads,
            "expected all threads to have a request in the queue",
            30000,
            200,
        );

        // Interrupt all queued operations, then wait until none of our tagged ops remain in
        // currentOp.
        assert.commandWorked(exemptConn.adminCommand({killAllSessions: []}));
        assert.soonRetryOnNetworkErrors(
            () => countQueuedOpsWithComment(exemptConn, kComment) === 0,
            "expected all queued threads to disappear from currentOp after killAllSessions",
            30000,
            200,
        );
    });

    withRateLimitingDisabled(exemptConn, () => {
        killQueuedOpsAndWaitForDrain(exemptConn, before);
        for (const t of threads) {
            t.join();
        }
    });

    const after = getRateLimiterStats(exemptConn);
    assert.gte(
        after.interruptedInQueue - before.interruptedInQueue,
        numThreads,
        "every thread's queued request should appear in interruptedInQueue",
    );
    assert.eq(
        after.addedToQueue - before.addedToQueue,
        after.removedFromQueue - before.removedFromQueue,
        "every queued request should be dequeued on interruption",
    );
}

// ---------------------------------------------------------------------------
// Test: Dynamic update of ingressRequestAdmissionMaxQueueDepth takes effect immediately.
//       Increasing the queue depth allows more requests to queue; decreasing to 0 causes
//       immediate rejections again.
// ---------------------------------------------------------------------------
function testDynamicQueueDepthUpdate(conn, exemptConn) {
    forceSlowRateBurstOne(exemptConn, {maxQueueDepth: 0});

    const conn2 = makeAuthConn(conn.host);

    // Consume burst then verify rejection with queue disabled.
    assert.commandWorked(conn2.getDB("test").runCommand({find: "col", filter: {}}));
    assert.commandFailedWithCode(
        conn2.getDB("test").runCommand({find: "col", filter: {}}),
        ErrorCodes.IngressRequestRateLimitExceeded,
        "should reject when queue disabled",
    );

    // Enable queuing.
    assert.commandWorked(
        exemptConn.adminCommand({setParameter: 1, ingressRequestAdmissionMaxQueueDepth: 5}),
    );

    const before = getRateLimiterStats(exemptConn);

    // Now a request that would have been rejected should queue instead.
    const kComment = "testDynamicQueueDepthUpdate";
    const t = new Thread(
        async function (host, maxTimeMS, comment) {
            const {makeAuthConn} = await import(
                "jstests/noPassthrough/admission/libs/ingress_request_rate_limiter_helper.js"
            );
            const c = makeAuthConn(host);
            return c.getDB("test").runCommand({find: "col", filter: {}, maxTimeMS, comment});
        },
        conn.host,
        kQueuedFindMaxTimeMS,
        kComment,
    );
    t.start();

    assert.soonRetryOnNetworkErrors(
        () => countQueuedOpsWithComment(exemptConn, kComment) >= 1,
        "expected request to enter queue after maxQueueDepth was increased",
        30000,
        200,
    );

    withRateLimitingDisabled(exemptConn, () => {
        killQueuedOpsAndWaitForDrain(exemptConn, before);
        t.join();
    });

    // Disable queuing again.
    assert.commandWorked(
        exemptConn.adminCommand({setParameter: 1, ingressRequestAdmissionMaxQueueDepth: 0}),
    );

    assert.commandFailedWithCode(
        conn2.getDB("test").runCommand({find: "col", filter: {}}),
        ErrorCodes.IngressRequestRateLimitExceeded,
        "should reject again after queue disabled",
    );
}

/**
 * Drains any requests left queued by earlier tests, and leaves the rate limiter disabled with the
 * fractional-rate override off.
 */
function resetTestState(exemptConn) {
    const before = getRateLimiterStats(exemptConn);
    assert.commandWorked(
        exemptConn.adminCommand({setParameter: 1, ingressRequestRateLimiterEnabled: false}),
    );
    killQueuedOpsAndWaitForDrain(exemptConn, before);
    disableFractionalRateOverride(exemptConn);
}

// ---------------------------------------------------------------------------
// Test: once the IRRL admits a request, queued or immediate, the operation keeps the measured wait
//       and records an admission against the ingress_request queue.
// ---------------------------------------------------------------------------
function testAdmittedOpRecordsIrrlQueueStats(conn, exemptConn, {queued}) {
    // Replenish the single token in the bucket after 5 seconds.
    configureRateLimiter(exemptConn, {ratePerSec: 0.2, burstSizeTokens: 1, maxQueueDepth: 5});

    if (queued) {
        // Empty the bucket so the measured request cannot be admitted straight away. Connection
        // setup happens while unauthenticated and is exempt, so only this find consumes the token.
        assert.commandWorked(
            makeAuthConn(conn.host).getDB("test").runCommand({find: "col", filter: {}}),
        );
    }

    // Hold the request open after it has been admitted and executed. Its admission is over by then,
    // so $currentOp shows what the completed admission recorded rather than a live snapshot.
    const kComment = `testAdmittedOpRecordsIrrlQueueStats_queued_${queued}`;
    assert.commandWorked(
        exemptConn.adminCommand({
            configureFailPoint: "waitAfterCommandFinishesExecution",
            mode: "alwaysOn",
            data: {comment: kComment},
        }),
    );

    const t = new Thread(
        async function (host, maxTimeMS, comment) {
            const {makeAuthConn} = await import(
                "jstests/noPassthrough/admission/libs/ingress_request_rate_limiter_helper.js"
            );
            const c = makeAuthConn(host);
            return c.getDB("test").runCommand({find: "col", filter: {}, maxTimeMS, comment});
        },
        conn.host,
        kQueuedFindMaxTimeMS,
        kComment,
    );

    let queue;
    assert.commandWorked(exemptConn.getDB("test").setProfilingLevel(0, -1));
    try {
        t.start();
        const admittedOp = waitForOperationToLeaveQueue(
            exemptConn.getDB("admin"),
            kComment,
            AdmissionQueue.IngressRequest,
        );
        queue = admittedOp.queues[AdmissionQueue.IngressRequest];
    } finally {
        assert.commandWorked(
            exemptConn.adminCommand({
                configureFailPoint: "waitAfterCommandFinishesExecution",
                mode: "off",
            }),
        );
        t.join();
        assert.commandWorked(exemptConn.getDB("test").setProfilingLevel(0, 100));
    }
    assert.commandWorked(t.returnData(), "the request should have been admitted");

    const log = assert.commandWorked(exemptConn.adminCommand({getLog: "global"})).log;
    const line = findMatchingLogLine(log, {id: 51803, command: "find", comment: kComment});
    assert.neq(line, null, "expected slow query log line for admitted request", {kComment});
    const slowLogQueue = JSON.parse(line).attr.queues[AdmissionQueue.IngressRequest];

    for (const [surface, stats] of [
        ["$currentOp", queue],
        ["slow query log", slowLogQueue],
    ]) {
        assert.eq(
            stats.admissions,
            1,
            `${surface}: an admitted request should record an admission against ${AdmissionQueue.IngressRequest}`,
            {stats},
        );
        if (queued) {
            assert.gt(stats.totalTimeQueuedMicros, 0, `${surface}: queued wait should be > 0`, {
                stats,
            });
        } else {
            assert.eq(
                stats.totalTimeQueuedMicros,
                0,
                `${surface}: an immediate admission should not queue`,
                {stats},
            );
        }
    }
}

const kTopologies = [
    {name: "standalone", runner: runTestStandalone},
    {name: "replset", runner: runTestReplSet},
    {name: "sharded", runner: runTestSharded},
];

const kTests = [
    testCurrentOpAndServerStatusReportIngressQueue,
    testMaxQueueDepthParameterValidation,
    testQueueDisabledRejectsImmediately,
    testConcurrentRequestsQueueAndSucceed,
    testQueueAtCapacityRejectsExcess,
    testInterruptedQueuedRequestsIncrementCounter,
    testDynamicQueueDepthUpdate,
];

for (const {name, runner} of kTopologies) {
    jsTest.log(`Running queuing suite on topology: ${name}`);
    runner({startupParams: kSlowRateBurstOneParams, auth: true}, (conn, exemptConn) => {
        for (const fn of kTests) {
            jsTest.log(`Running ${fn.name} on topology: ${name}`);
            resetTestState(exemptConn);
            fn(conn, exemptConn);
        }
    });
}

// This one depends on a token bucket that refills slowly enough for a single request to observably
// queue and then be admitted, which the multi-node topologies' background traffic disturbs, so it
// runs on a standalone only.
jsTest.log("Running testAdmittedOpRecordsIrrlQueueStats on topology: standalone");
runTestStandalone({startupParams: kSlowRateBurstOneParams, auth: true}, (conn, exemptConn) => {
    for (const queued of [true, false]) {
        resetTestState(exemptConn);
        testAdmittedOpRecordsIrrlQueueStats(conn, exemptConn, {queued});
    }
});
