import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {
    ChangeStreamWatchMode,
    changeStreamPassthroughType,
} from "jstests/libs/query/change_stream_util.js";

// The single-document-lookup engine that enriched an updateLookup change event with its post-image.
// The serverStatus key under 'changeStreams.updateLookup' is the value of each constant.
export const UpdateLookupExecutor = Object.freeze({
    kAggregation: "aggregation",
    kExpress: "express",
    kSBE: "sbe",
});

// The engine expected to handle an updateLookup given the stream's watch level (defaults to the
// suite's passthrough level). Collection-level streams have a fixed lookup namespace and use the
// caching SBE executor; db/cluster-level streams look up a different namespace per event and use
// Express. featureFlagChangeStreamOptimizedUpdateLookup is default-on and not FCV-gated, so the
// flag is assumed enabled everywhere these tests run.
export function expectedUpdateLookupEngine(watchMode = changeStreamPassthroughType()) {
    return watchMode === ChangeStreamWatchMode.kCollection
        ? UpdateLookupExecutor.kSBE
        : UpdateLookupExecutor.kExpress;
}

// Reads the updateLookup single-document-lookup deltas out of a serverStatus metrics diff, keyed by
// engine (UpdateLookupExecutor.kSBE/kExpress/kAggregation), treating any missing leaf as 0.
export function readUpdateLookupDelta(delta) {
    const ul = (delta.changeStreams && delta.changeStreams.updateLookup) || {};
    const leaf = (engine, field) => (ul[engine] && ul[engine][field]) || 0;
    const result = {};
    for (const engine of Object.values(UpdateLookupExecutor)) {
        result[engine] = {
            found: leaf(engine, "found"),
            notFound: leaf(engine, "notFound"),
            notHandled: leaf(engine, "notHandled"),
            latencyCount: ((ul[engine] && ul[engine].latencyMicros) || {}).totalCount || 0,
        };
    }
    return result;
}

// Reads the v2 shard-targeting metrics deltas out of a serverStatus metrics diff, treating any
// missing leaf as 0: topologyState per-state entry counters, the currently-degraded gauge,
// targeterScope handler installations (per (scope, db-presence) for collection/database, a single
// counter for allDatabases), controlEvents per-type counters, and placementHistoryLookup outcome
// counters ('latencyCount' is the latency histogram's recorded observation count).
export function readShardTargetingDelta(delta) {
    const st = (delta.changeStreams && delta.changeStreams.shardTargeting) || {};
    const phl = st.placementHistoryLookup || {};
    return {
        topologyState: st.topologyState || {},
        degraded: st.degraded || 0,
        targeterScope: st.targeterScope || {},
        controlEvents: st.controlEvents || {},
        placementHistoryLookup: phl,
        placementHistoryLookupLatencyCount: (phl.latencyMillis || {}).totalCount || 0,
    };
}

/**
 * combine() numeric value of server status metrics between 'a' and 'b'.
 */
function _combineMetrics(a, b, combine) {
    if (typeof b === "number") {
        return combine(typeof a === "number" ? a : 0, b);
    }

    if (typeof b === "object" && b !== null) {
        // NumberLong / NumberInt override valueOf() to return a primitive JS number.
        if (typeof b.valueOf() === "number") {
            const aVal = a != null && typeof a.valueOf === "function" ? a.valueOf() : 0;
            return combine(aVal, b.valueOf());
        }

        const kNonCombinableTypes = [Timestamp, Date, ObjectId, BinData, NumberDecimal];
        if (!kNonCombinableTypes.some((BsonType) => b instanceof BsonType)) {
            const result = {};
            for (const key of Object.keys(b)) {
                result[key] = _combineMetrics(a != null ? a[key] : undefined, b[key], combine);
            }
            return result;
        }
    }
    return b;
}

/**
 * Returns the sum, over every shard node of the fixture (or the replica set nodes), of the
 * serverStatus metric 'changeStreams.<metricName>'.
 */
export function getChangeStreamMetricFromShardsSum(testDB, metricName) {
    return FixtureHelpers.mapOnEachShardNode({
        db: testDB,
        func: (db) => db.serverStatus().metrics.changeStreams[metricName],
    }).reduce((total, val) => total + val, 0);
}

// Helper object for retrieving change stream metrics from the 'serverStatus' command's output.
export class ServerStatusMetrics {
    static getCsCursorTotalOpened(db) {
        return this.getCsMetrics(db).cursor.totalOpened;
    }

    static getCsCursorLifespan(db) {
        return this.getCsMetrics(db).cursor.lifespan;
    }

    static getCsCursorOpenTotal(db) {
        return this.getCsMetrics(db).cursor.open.total;
    }

    static getCsCursorOpenPinned(db) {
        return this.getCsMetrics(db).cursor.open.pinned;
    }

    static getCsCursorOptionBatchSize(db) {
        return this.getCsMetrics(db).option.cursor.batchSize;
    }

    static getCsCursorOptionMaxAwaitTimeMS(db) {
        return this.getCsMetrics(db).option.cursor.maxAwaitTimeMS;
    }

    static getSsMetrics(db) {
        return assert.commandWorked(db.adminCommand({serverStatus: 1, metrics: 1})).metrics;
    }

    static getCsMetrics(db) {
        return this.getSsMetrics(db).changeStreams;
    }

    /**
     * Reads the allowEndOfTransaction gauge from this node's serverStatus; undefined when absent
     * (older binaries in multiversion runs predate the metric).
     */
    static getAllowEndOfTransactionGauge(db) {
        return (this.getCsMetrics(db).endOfTransaction || {}).allowEndOfTransaction;
    }

    /**
     * Reads the router-side end-of-transaction tracked-bytes gauge from this node's serverStatus;
     * undefined when absent (older binaries in multiversion runs predate the metric).
     */
    static getEndOfTransactionTrackedBytes(db) {
        const endOfTransaction = this.getCsMetrics(db).endOfTransaction || {};
        const transactions = (endOfTransaction.synthesis || {}).transactions || {};
        return transactions.trackedBytes;
    }

    /**
     * Reads end-of-transaction metric deltas out of a serverStatus metrics diff, treating missing
     * leaves as 0.
     */
    static extractEndOfTransactionDelta(delta) {
        const cs = delta.changeStreams || {};
        const eventEot = (cs.event || {}).endOfTransaction || {};
        const eot = cs.endOfTransaction || {};
        const transactions = (eot.synthesis || {}).transactions || {};
        return {
            transformed: eventEot.transformed || 0,
            emitted: eventEot.emitted || 0,
            control: eventEot.control || 0,
            lookbackDistanceExceeded: eot.lookbackDistanceExceeded || 0,
            pbrtBumps: (eot.synthesis || {}).pbrtBumps || 0,
            tracked: transactions.tracked || 0,
            trackedBytes: transactions.trackedBytes || 0,
            evictedEntries: transactions.evictedEntries || 0,
            requiredMissingMetadata: eot.requiredMissingMetadata || 0,
            rebuildsSucceeded: (eot.rebuilds || {}).succeeded || 0,
            rebuildsFailed: (eot.rebuilds || {}).failed || 0,
            rebuildTimeMicrosCount: (eot.rebuildTimeMicros || {}).totalCount || 0,
        };
    }

    static getCsErrorMetrics(db) {
        return this.getCsMetrics(db).error;
    }

    /**
     * Returns serverStatus metrics summed across every data-bearing node in the fixture (every
     * node of a plain replica set, or every node of each shard for a sharded cluster).
     */
    static getSsMetricsAcrossCluster(db) {
        const responses = FixtureHelpers.runCommandOnAllShards({
            db,
            cmdObj: {serverStatus: 1, metrics: 1},
            primaryNodeOnly: false,
        });
        // Sum the per-node metrics into a single cluster-wide snapshot before diffing.
        return responses.reduce(
            (acc, res) => _combineMetrics(acc, res.metrics, (a, b) => a + b),
            {},
        );
    }

    /**
     * Snapshots getSsMetricsAcrossCluster() before fn(), runs fn(), and returns the delta (after -
     * before), treating a missing before-leaf as 0. Callers don't need to know or care whether
     * they're talking to a replica set or a sharded cluster.
     */
    static withServerStatusMetricsAcrossCluster(db, fn) {
        const before = this.getSsMetricsAcrossCluster(db);
        fn();
        const after = this.getSsMetricsAcrossCluster(db);
        return _combineMetrics(before, after, (beforeVal, afterVal) => afterVal - beforeVal);
    }

    /**
     * Single-connection counterpart of withServerStatusMetricsAcrossCluster(), for tests that
     * only ever execute on the node they're connected to.
     */
    static withServerStatusMetrics(db, fn) {
        const before = this.getSsMetrics(db);
        fn();
        const after = this.getSsMetrics(db);
        return _combineMetrics(before, after, (beforeVal, afterVal) => afterVal - beforeVal);
    }

    static getCsThroughputMetrics(db) {
        const cursor = this.getCsMetrics(db).cursor;
        return {
            docsReturned: cursor.docsReturned,
            bytesReturned: cursor.bytesReturned,
            batchesReturned: cursor.batchesReturned,
            docsExamined: cursor.docsExamined,
            bytesRead: cursor.bytesRead,
        };
    }
}

// Temporarily overrides a nested TestData field at a dot-notation path with 'newValue',
// saving the original so it can be restored via 'restore()'.
export function TestDataModifyGuard(fieldPath, newValue) {
    this.path = fieldPath.split(".");
    this.pathSwap = function (newValue) {
        return this.path.reduce((obj, part, i) => {
            if (!obj || typeof obj !== "object") {
                throw new Error(
                    `could not traverse path component "${part}" because ${toJsonForLog(obj)} is not an object`,
                );
            }
            if (i === this.path.length - 1) {
                const originalValue = obj[part];
                if (newValue === undefined) {
                    delete obj[part];
                } else {
                    obj[part] = newValue;
                }
                return originalValue;
            }
            if (!obj.hasOwnProperty(part)) {
                throw new Error(`could not find property "${part}" in ${toJsonForLog(obj)}`);
            }
            return obj[part];
        }, TestData);
    };
    this.originalValue = this.pathSwap(newValue);
    this.restore = function () {
        this.pathSwap(this.originalValue);
    };
}
