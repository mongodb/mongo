/**
 * Test the queryStats related serverStatus metrics.
 * @tags: [requires_fcv_72]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";

const noRateLimit = {
    internalQueryStatsSampleRate: 1,
    internalQueryStatsWriteCmdSampleRate: 1,
};

/**
 * Returns the number of cores on this machine if it is known. Otherwise return 'undefined.'
 */
function numberOfCores(db) {
    const hostinfo = assert.commandWorked(db.hostInfo());
    if (hostinfo.os.type == "") {
        // We don't know the number of cores on this platform.
        return undefined;
    }
    return hostinfo.system.numCores;
}

/** Measures the per-entry size from the store's own accounting with a single warmup query. */
function measureEntrySizeBytes(testDB, coll) {
    const metricsBefore = testDB.serverStatus().metrics.queryStats;

    // A single entry cannot collide across cache partitions and evict on many-core hosts.
    const kFirstFieldNumber = 1000;
    const cmdRes = assert.commandWorked(
        testDB.runCommand({find: coll.getName(), filter: {["foo" + kFirstFieldNumber]: "bar"}}),
    );
    new DBCommandCursor(testDB, cmdRes).itcount();

    const metricsAfter = testDB.serverStatus().metrics.queryStats;
    const numNewEntries = metricsAfter.numEntries - metricsBefore.numEntries;
    const sizeGrowthBytes =
        metricsAfter.queryStatsStoreSizeEstimateBytes -
        metricsBefore.queryStatsStoreSizeEstimateBytes;
    // A stalled entry or byte counter would make the caller's loop count zero or infinite.
    assert.gt(numNewEntries, 0, {before: metricsBefore, after: metricsAfter});
    assert.gt(sizeGrowthBytes, 0, {before: metricsBefore, after: metricsAfter});

    // The measurement window must be eviction-free.
    assert.eq(metricsAfter.numEvicted, metricsBefore.numEvicted, {
        before: metricsBefore,
        after: metricsAfter,
    });

    // Entries budget a few KB; a measurement above 64KB means the accounting is broken.
    const entrySizeBytes = sizeGrowthBytes / numNewEntries;
    assert.lt(entrySizeBytes, 64 * 1024, {before: metricsBefore, after: metricsAfter});

    return {entrySizeBytes, nextFieldNumber: kFirstFieldNumber + 1};
}

/** Adds ~2MB of data, sizing the insert loop from the per-entry size measured during warmup. */
function addApprox2MBOfStatsData(testDB, coll) {
    const k2MB = 2 * 1024 * 1024;
    const {entrySizeBytes, nextFieldNumber} = measureEntrySizeBytes(testDB, coll);

    const cmdObjTemplate = {find: coll.getName()};
    const nIterations = Math.ceil(k2MB / entrySizeBytes);
    for (let i = nextFieldNumber; i < nextFieldNumber + nIterations; i++) {
        const cmdObj = cmdObjTemplate;
        cmdObj.filter = {["foo" + i]: "bar"};
        const cmdRes = assert.commandWorked(testDB.runCommand(cmdObj));
        new DBCommandCursor(testDB, cmdRes).itcount();
    }
    // After inserting 'nIterations' new query shapes, at least 1/4 of them should have ended up in
    // the query stats store. We might have expected _all_ of them to end up in there, but we are
    // purposely trying to trigger eviction here, so we expect it not to have gotten all of them.
    assert.gte(
        4 * testDB.serverStatus().metrics.queryStats.numEntries,
        nIterations,
        testDB.serverStatus().metrics.queryStats,
    );
}

/**
 * Tests that when the query stats store is reset to a size of 0, then the metrics should also go
 * back to 0.
 */
function assertCountersAreZeroAfterReset(testDB) {
    assert.commandWorked(
        testDB.adminCommand({setParameter: 1, internalQueryStatsCacheSize: "0MB"}),
    );
    const metricSnapshot = testDB.serverStatus().metrics.queryStats;
    assert.eq(0, metricSnapshot.numEntries, metricSnapshot);
    assert.eq(0, metricSnapshot.queryStatsStoreSizeEstimateBytes, metricSnapshot);
    assert.eq(0, metricSnapshot.maxSizeBytes, metricSnapshot);
}

/**
 * Test serverStatus metric which counts the number of requests for which queryStats is not
 * collected due to rate-limiting.
 *
 * testOptions must include `samplingRate` and `numRequests` number fields;
 *  e.g., { samplingRate : -1, numRequests : 20 }
 */
function countRateLimitedRequestsTest(testDB, coll, testOptions) {
    const numRateLimitedRequestsBefore =
        testDB.serverStatus().metrics.queryStats.numRateLimitedRequests;
    assert.eq(numRateLimitedRequestsBefore, 0);

    coll.insert({a: 0});

    // Running numRequests / 2 times since we dispatch two requests per iteration
    for (let i = 0; i < testOptions.numRequests / 2; i++) {
        coll.find({a: 0}).toArray();
        coll.aggregate([{$match: {a: 1}}]);
    }

    const numRateLimitedRequestsAfter =
        testDB.serverStatus().metrics.queryStats.numRateLimitedRequests;

    if (testOptions.samplingRate === 0) {
        // queryStats should not be collected for any requests.
        assert.eq(numRateLimitedRequestsAfter, testOptions.numRequests);
    } else if (testOptions.samplingRate >= testOptions.numRequests) {
        // queryStats should be collected for all requests.
        assert.eq(numRateLimitedRequestsAfter, 0);
    } else {
        // queryStats should be collected for some but not all requests.
        assert.gt(numRateLimitedRequestsAfter, 0);
        assert.lt(numRateLimitedRequestsAfter, testOptions.numRequests);
    }
}

function queryStatsStoreSizeEstimateTest(testDB, coll) {
    const startingSize = testDB.serverStatus().metrics.queryStats.queryStatsStoreSizeEstimateBytes;
    let halfWayPointSize;
    // Only using three digit numbers (eg 100, 101) means the string length will be the same for all
    // entries and therefore the key size will be the same for all entries, which makes predicting
    // the total size of the store clean and easy.
    for (let i = 100; i < 200; i++) {
        coll.aggregate([{$match: {["foo" + i]: "bar"}}]).itcount();
        if (i == 150) {
            halfWayPointSize =
                testDB.serverStatus().metrics.queryStats.queryStatsStoreSizeEstimateBytes;
        }
    }
    // Confirm that queryStats store has grown and size is non-zero.
    assert.gt(halfWayPointSize, startingSize);
    let fullSize = testDB.serverStatus().metrics.queryStats.queryStatsStoreSizeEstimateBytes;
    assert.gt(fullSize, 0);
    // Make sure the final queryStats store size is twice as much as the halfway point size (+/-
    // 5%). First subtract starting size so that internal queries don't skew our comparisons.
    halfWayPointSize -= startingSize;
    fullSize -= startingSize;
    assert(
        fullSize >= halfWayPointSize * 1.95 && fullSize <= halfWayPointSize * 2.05,
        tojson({fullSize, halfWayPointSize}),
    );
}

function queryStatsStoreWriteErrorsTest(testDB, coll) {
    const debugBuild = testDB.adminCommand("buildInfo").debug;
    if (debugBuild) {
        jsTestLog("Skipping queryStats store write errors test because debug build will tassert.");
        return;
    }

    const errorsBefore = testDB.serverStatus().metrics.queryStats.numQueryStatsStoreWriteErrors;
    for (let i = 0; i < 5; i++) {
        // Command should succeed and record the error.
        let query = {};
        query["foo" + i] = "bar";
        coll.aggregate([{$match: query}]).itcount();
    }

    // Make sure that we recorded a write error for each run.
    assert.eq(
        testDB.serverStatus().metrics.queryStats.numQueryStatsStoreWriteErrors,
        errorsBefore + 5,
    );
}

/**
 * Test that running the $queryStats aggregation stage correctly does or does not impact
 * serverStatus counters (whichever is applicable).
 */
function queryStatsAggregationStageTest(testDB, coll) {
    assert.gte(testDB.serverStatus().metrics.queryStats.queryStatsStoreSizeEstimateBytes, 0);
    assert.eq(testDB.serverStatus().metrics.queryStats.numEvicted, 0);

    // Insert some query stats data and capture "before" serverStatus metrics. It doesn't matter how
    // many we insert as long as it fits in one batch (so that the $queryStats cursor is exhausted
    // on the first call).
    for (let i = 100; i < 150; i++) {
        coll.aggregate([{$match: {["foo" + i]: "bar"}}]).itcount();
    }

    let sizeBefore = testDB.serverStatus().metrics.queryStats.queryStatsStoreSizeEstimateBytes;
    const evictedBefore = testDB.serverStatus().metrics.queryStats.numEvicted;

    // Run a $queryStats pipeline. We should insert a new entry for this query.
    assert.commandWorked(
        testDB.adminCommand({aggregate: 1, pipeline: [{$queryStats: {}}], cursor: {}}),
    );

    assert.eq(
        testDB.serverStatus().metrics.queryStats.numEvicted,
        evictedBefore,
        "$queryStats should not have triggered evictions",
    );
    assert.gt(
        testDB.serverStatus().metrics.queryStats.queryStatsStoreSizeEstimateBytes,
        sizeBefore,
        "$queryStats pipeline should have been added to the query stats store",
    );
    sizeBefore = testDB.serverStatus().metrics.queryStats.queryStatsStoreSizeEstimateBytes;

    // Now run $queryStats again. The command should be fully read-only.
    assert.commandWorked(
        testDB.adminCommand({aggregate: 1, pipeline: [{$queryStats: {}}], cursor: {}}),
    );

    assert.eq(
        testDB.serverStatus().metrics.queryStats.numEvicted,
        evictedBefore,
        "$queryStats should not have triggered evictions",
    );
    assert.eq(
        testDB.serverStatus().metrics.queryStats.queryStatsStoreSizeEstimateBytes,
        sizeBefore,
        "$queryStats pipeline should not have impacted query stats store size",
    );
}

/**
 * Test the 'maxSizeBytes' and 'numPartitions' metrics.
 */
describe("maxSizeBytes and numPartitions metrics", function () {
    let smallCacheConn;
    let smallCacheTestDB;
    let smallCacheNumPartitions;

    // Shared so the partition-count comparison below is self-sufficient when run through a filter.
    before(function () {
        smallCacheConn = MongoRunner.runMongod({
            setParameter: {internalQueryStatsCacheSize: "2MB"},
        });
        smallCacheTestDB = smallCacheConn.getDB("test");
        smallCacheNumPartitions = smallCacheTestDB.serverStatus().metrics.queryStats.numPartitions;
    });

    after(function () {
        if (smallCacheConn) {
            MongoRunner.stopMongod(smallCacheConn);
        }
    });

    describe("when configured with a small cache", function () {
        it("reports maxSizeBytes matching the configured cache size", function () {
            const metrics = smallCacheTestDB.serverStatus().metrics.queryStats;
            assert.eq(2 * 1024 * 1024, metrics.maxSizeBytes, metrics);
            assert.gt(smallCacheNumPartitions, 0, metrics);
        });
    });

    // Then increase the cache size to something much larger which should result in a greater number
    // of partitions. Since the number of partitions is in part based on the number of cores on the
    // machine, we will be somewhat relaxed with the assertion here.
    describe("when configured with a much larger cache", function () {
        before(function () {
            this.conn = MongoRunner.runMongod({setParameter: {internalQueryStatsCacheSize: "1GB"}});
            this.testDB = this.conn.getDB("test");
        });

        after(function () {
            if (this.conn) {
                MongoRunner.stopMongod(this.conn);
            }
        });

        it("reports a greater number of partitions", function () {
            const metrics = this.testDB.serverStatus().metrics.queryStats;
            assert.eq(1 * 1024 * 1024 * 1024, metrics.maxSizeBytes, metrics);
            // We cap each partition at 16MB, so 1GB/16MB = 62.5 (rounded to 63) is the new expected
            // number of partitions. This is expected to be greater than what we started with.
            if (friendlyEqual(metrics.numPartitions, smallCacheNumPartitions)) {
                // What we started with was probably just equal to minimum number of partitions: the
                // number of cores on this machine. If for example this machine had 100 cores, both
                // cases would hit this minimum and we'd end up in this special case where they are
                // equal:
                assert.eq(smallCacheNumPartitions, numberOfCores(this.testDB));
            } else {
                assert.gt(metrics.numPartitions, smallCacheNumPartitions, metrics);
            }
        });

        it("reflects a runtime cache size change in maxSizeBytes but not numPartitions", function () {
            const metrics = this.testDB.serverStatus().metrics.queryStats;

            // Test that you can change it at runtime and have it reflected.
            assert.commandWorked(
                this.conn
                    .getDB("admin")
                    .runCommand({setParameter: 1, internalQueryStatsCacheSize: "8MB"}),
            );
            const metricsPostGrowth = this.testDB.serverStatus().metrics.queryStats;
            const debugInfo = {original: metrics, postGrowth: metricsPostGrowth};
            assert.eq(8 * 1024 * 1024, metricsPostGrowth.maxSizeBytes, debugInfo);
            // You might expect the number of partitions to change based on that adjustment.
            // This won't happen until restart, since doing so at runtime would be a correctness and
            // performance challenge while the data structure is being accessed concurrently.
            assert.eq(metricsPostGrowth.numPartitions, metrics.numPartitions, debugInfo);
        });
    });
});

/**
 * In this configuration, we insert enough entries into the queryStats store to trigger LRU
 * eviction.
 */
describe("query stats eviction with a 1MB cache", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({
            setParameter: {...noRateLimit, internalQueryStatsCacheSize: "1MB"},
        });
        this.testDB = this.conn.getDB("test");
        this.coll = this.testDB[jsTestName()];
    });

    after(function () {
        if (this.conn) {
            MongoRunner.stopMongod(this.conn);
        }
    });

    it("evicts least recently used entries once the store outgrows the cache", function () {
        const beforeMetrics = this.testDB.serverStatus().metrics.queryStats;
        assert.eq(beforeMetrics.numEvicted, 0);
        addApprox2MBOfStatsData(this.testDB, this.coll);
        const afterMetrics = this.testDB.serverStatus().metrics.queryStats;
        assert.gt(afterMetrics.numEvicted, 0, afterMetrics);
    });
});

/**
 * In this configuration, eviction is triggered only when the queryStats store size is reset.
 *
 * The store must stay comfortably larger than the ~2MB of data 'addApprox2MBOfStatsData' inserts,
 * so filling it does not evict anything on its own.
 */
describe("query stats eviction with an 8MB cache", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({
            setParameter: {...noRateLimit, internalQueryStatsCacheSize: "8MB"},
        });
        this.testDB = this.conn.getDB("test");
        this.coll = this.testDB[jsTestName()];
    });

    after(function () {
        if (this.conn) {
            MongoRunner.stopMongod(this.conn);
        }
    });

    it("does not evict while the data fits, then evicts once the cache size is reset", function () {
        const beforeMetrics = this.testDB.serverStatus().metrics.queryStats;
        assert.eq(beforeMetrics.numEvicted, 0);
        addApprox2MBOfStatsData(this.testDB, this.coll);

        // The inserted data fits well within the cache, so no entry has been evicted yet.
        const midMetrics = this.testDB.serverStatus().metrics.queryStats;
        assert.eq(midMetrics.numEvicted, 0);
        assert.gt(midMetrics.numEntries, 0);

        // Make sure number of evicted entries increases when the cache size is reset, which forces
        // out least recently used entries to meet the new, smaller size requirement.
        assert.commandWorked(
            this.conn
                .getDB("admin")
                .runCommand({setParameter: 1, internalQueryStatsCacheSize: "1MB"}),
        );
        const endMetrics = this.testDB.serverStatus().metrics.queryStats;
        assert.eq(endMetrics.maxSizeBytes, 1 * 1024 * 1024, endMetrics);
        assert.gt(endMetrics.numEvicted, 0, endMetrics);
        // Eviction should shrink the number of entries in the store.
        assert.gt(midMetrics.numEntries, endMetrics.numEntries, {mid: midMetrics, end: endMetrics});

        assertCountersAreZeroAfterReset(this.testDB);
    });
});

/**
 * In this configuration, every query is sampled, so no requests should be rate-limited.
 */
describe("rate-limited request counting with every query sampled", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({setParameter: noRateLimit});
        this.testDB = this.conn.getDB("test");
        this.coll = this.testDB[jsTestName()];
    });

    after(function () {
        if (this.conn) {
            MongoRunner.stopMongod(this.conn);
        }
    });

    it("does not rate-limit any requests", function () {
        countRateLimitedRequestsTest(this.testDB, this.coll, {
            samplingRate: 2147483647,
            numRequests: 20,
        });
    });
});

/**
 * In this configuration, the sampling rate is set so that some but not all requests are
 * rate-limited.
 */
describe("rate-limited request counting with a limited sampling rate", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({
            setParameter: {internalQueryStatsRateLimit: 10, internalQueryStatsSampleRate: 0},
        });
        this.testDB = this.conn.getDB("test");
        this.coll = this.testDB[jsTestName()];
    });

    after(function () {
        if (this.conn) {
            MongoRunner.stopMongod(this.conn);
        }
    });

    it("rate-limits some but not all requests", function () {
        countRateLimitedRequestsTest(this.testDB, this.coll, {samplingRate: 10, numRequests: 20});
    });
});

/**
 * Sample all queries and assert that the size of queryStats store is equal to num entries * entry
 * size
 */
describe("query stats store size estimate", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({setParameter: noRateLimit});
        this.testDB = this.conn.getDB("test");
        this.coll = this.testDB[jsTestName()];
    });

    after(function () {
        if (this.conn) {
            MongoRunner.stopMongod(this.conn);
        }
    });

    it("grows linearly with the number of uniformly sized entries", function () {
        queryStatsStoreSizeEstimateTest(this.testDB, this.coll);
    });
});

/**
 * Use a very small queryStats store size and assert that errors in writing to the queryStats store
 * are tracked.
 */
describe("query stats store write errors", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({
            setParameter: {...noRateLimit, internalQueryStatsCacheSize: "0.00001MB"},
        });
        this.testDB = this.conn.getDB("test");
        this.coll = this.testDB[jsTestName()];
    });

    after(function () {
        if (this.conn) {
            MongoRunner.stopMongod(this.conn);
        }
    });

    it("are tracked for each failed run", function () {
        queryStatsStoreWriteErrorsTest(this.testDB, this.coll);
    });
});

/**
 * Tests that running the $queryStats aggregation stage correctly does or does not impact
 * serverStatus counters (whichever is applicable).
 */
describe("$queryStats aggregation stage", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({
            setParameter: {...noRateLimit, internalQueryStatsCacheSize: "2MB"},
        });
        this.testDB = this.conn.getDB("test");
        this.coll = this.testDB[jsTestName()];
    });

    after(function () {
        if (this.conn) {
            MongoRunner.stopMongod(this.conn);
        }
    });

    it("does not impact the query stats store counters when read-only", function () {
        queryStatsAggregationStageTest(this.testDB, this.coll);
    });
});
