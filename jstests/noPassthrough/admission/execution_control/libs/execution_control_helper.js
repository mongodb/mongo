/**
 * Helper functions for execution control tests.
 *
 * This module provides utilities for testing execution control features including:
 * - Concurrency adjustment algorithms (fixed vs throughput probing)
 * - Operation prioritization (heuristic and background task deprioritization)
 * - Ticket management and statistics
 */

import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {findMatchingLogLine} from "jstests/libs/log.js";

/**
 * Concurrency adjustment algorithm names.
 */
export const kFixedConcurrentTransactionsAlgorithm = "fixedConcurrentTransactions";
export const kFixedConcurrentTransactionsWithPrioritizationAlgorithm =
    "fixedConcurrentTransactionsWithPrioritization";
export const kThroughputProbingAlgorithm = "throughputProbing";

/**
 * Sets an execution control server parameter on the specified node.
 */
function setExecutionControlParameter(node, parameterName, value) {
    assert.commandWorked(node.adminCommand({setParameter: 1, [parameterName]: value}));
}

/**
 * Gets an execution control server parameter value from the specified node.
 */
function getExecutionControlParameter(node, parameterName) {
    const result = assert.commandWorked(node.adminCommand({getParameter: 1, [parameterName]: 1}));
    return result[parameterName];
}

/**
 * Sets the execution control queue depth for the normal priority read pool.
 */
export function setExecutionControlReadMaxQueueDepth(node, depth) {
    setExecutionControlParameter(node, "executionControlReadMaxQueueDepth", depth);
}

/**
 * Sets the execution control queue depth for the low priority read pool.
 */
export function setExecutionControlReadLowPriorityMaxQueueDepth(node, depth) {
    setExecutionControlParameter(node, "executionControlReadLowPriorityMaxQueueDepth", depth);
}

/**
 * Sets the execution control concurrency adjustment algorithm.
 */
export function setExecutionControlAlgorithm(node, algorithm) {
    setExecutionControlParameter(node, "executionControlConcurrencyAdjustmentAlgorithm", algorithm);
}

/**
 * Gets the current execution control concurrency adjustment algorithm.
 */
export function getExecutionControlAlgorithm(node) {
    return getExecutionControlParameter(node, "executionControlConcurrencyAdjustmentAlgorithm");
}

/**
 * Enables or disables the global deprioritization gate.
 */
export function setDeprioritizationGate(node, enabled) {
    setExecutionControlParameter(node, "executionControlDeprioritizationGate", enabled);
}

/**
 * Enables or disables heuristic deprioritization for long-running operations.
 */
export function setHeuristicDeprioritization(node, enabled) {
    setExecutionControlParameter(node, "executionControlHeuristicDeprioritization", enabled);
}

/**
 * Sets the heuristic deprioritization threshold for long-running operations.
 */
export function setHeuristicDeprioritizationThreshold(node, threshold) {
    setExecutionControlParameter(
        node,
        "executionControlHeuristicNumAdmissionsDeprioritizeThreshold",
        threshold,
    );
}

/**
 * Enables or disables background task deprioritization (for index builds, TTL, range deletions).
 */
export function setBackgroundTaskDeprioritization(node, enabled) {
    setExecutionControlParameter(node, "executionControlBackgroundTasksDeprioritization", enabled);
}

/**
 * Retrieves the execution control statistics from serverStatus.
 */
export function getExecutionControlStats(node) {
    return node.getDB("admin").serverStatus().queues.execution;
}

/**
 * Gets the count of finished low-priority read operations.
 */
export function getLowPriorityReadCount(node) {
    return node.adminCommand({serverStatus: 1}).queues.execution.read.lowPriority
        .finishedProcessing;
}

/**
 * Gets the count of finished low-priority write operations.
 */
export function getLowPriorityWriteCount(node) {
    return node.adminCommand({serverStatus: 1}).queues.execution.write.lowPriority
        .finishedProcessing;
}

/**
 * Makes `node` hold every non-exempt execution control ticket for `holdTimeMS` after it's acquired.
 * If `comment` is given, only operations with that comment are held. If `appName` is given, only
 * operations whose client application name starts with it are held. If `backgroundTasksOnly` is
 * true, only background tasks are held. Returns the failpoint, which the caller is responsible for
 * turning off.
 */
export function holdTicketsAfterAcquisition(
    node,
    {holdTimeMS, comment, appName, backgroundTasksOnly = false} = {},
) {
    const data = {holdTimeMS, backgroundTasksOnly};
    if (comment !== undefined) {
        data.comment = comment;
    }
    if (appName !== undefined) {
        data.appName = appName;
    }
    return configureFailPoint(node, "executionControlHoldTicketAfterAcquisition", data);
}

/**
 * Gets the total number of operations that have been deprioritized.
 */
export function getTotalDeprioritizationCount(node) {
    return node.adminCommand({serverStatus: 1}).queues.execution.totalDeprioritizations;
}

/**
 * Gets the total number of operations that have been marked non-deprioritizable.
 */
export function getTotalMarkedNonDeprioritizableCount(node) {
    return node.adminCommand({serverStatus: 1}).queues.execution.totalMarkedNonDeprioritizable;
}

export function getNormalPriorityFinishedCount(node) {
    const stats = getExecutionControlStats(node);
    return (
        (stats.read?.normalPriority?.finishedProcessing || 0) +
        (stats.write?.normalPriority?.finishedProcessing || 0)
    );
}

/**
 * Sets execution control ticket limits for normal and low priority pools.
 */
export function setExecutionControlTickets(node, limits = {}) {
    const paramMap = {
        read: "executionControlConcurrentReadTransactions",
        write: "executionControlConcurrentWriteTransactions",
        readLowPriority: "executionControlConcurrentReadLowPriorityTransactions",
        writeLowPriority: "executionControlConcurrentWriteLowPriorityTransactions",
    };

    for (const [key, paramName] of Object.entries(paramMap)) {
        if (limits[key] === undefined || limits[key] === null) {
            continue;
        }
        assert.commandWorked(node.adminCommand({setParameter: 1, [paramName]: limits[key]}));
    }
}

/**
 * Generates a random lowercase alphabetic string of specified length.
 */
export function generateRandomString(length) {
    const chars = "abcdefghijklmnopqrstuvwxyz";
    let result = "";
    for (let i = 0; i < length; i++) {
        result += chars.charAt(Math.floor(Math.random() * chars.length));
    }
    return result;
}

/**
 * Inserts test documents into a collection with configurable options.
 */
export function insertTestDocuments(coll, documentCount, options = {}) {
    const {
        startId = 0,
        payloadSize = 256,
        includeRandomString = false,
        randomStringLength = 100,
        extraFields = {},
        docGenerator = null,
    } = options;

    const bulk = coll.initializeUnorderedBulkOp();
    const payload = "x".repeat(payloadSize);

    for (let i = startId; i < startId + documentCount; i++) {
        if (docGenerator) {
            // Use custom document generator if provided
            bulk.insert(docGenerator(i, payload));
        } else {
            // Use default document structure
            const doc = {_id: i, payload: payload, ...extraFields};
            if (includeRandomString) {
                doc.randomStr = generateRandomString(randomStringLength);
            }
            bulk.insert(doc);
        }
    }

    return assert.commandWorked(bulk.execute());
}

export function setExecutionControlDeprioritizationExemptions(node, appNames) {
    assert.commandWorked(
        node.adminCommand({
            setParameter: 1,
            executionControlApplicationDeprioritizationExemptions: {appNames: appNames},
        }),
    );
}

export function getExecutionControlDeprioritizationExemptions(node) {
    const result = assert.commandWorked(
        node.adminCommand({
            getParameter: 1,
            executionControlApplicationDeprioritizationExemptions: 1,
        }),
    );
    return result.executionControlApplicationDeprioritizationExemptions;
}

/**
 * Returns the attributes of the slow query log line on `node` for the `commandName` command tagged
 * with `comment`.
 */
export function getSlowQueryLogAttrs(node, {commandName, comment}) {
    const log = assert.commandWorked(node.adminCommand({getLog: "global"})).log;
    const logLine = findMatchingLogLine(log, {msg: "Slow query", command: commandName, comment});
    assert(logLine, "Could not find the slow query log line", {commandName, comment});
    return JSON.parse(logLine).attr;
}
