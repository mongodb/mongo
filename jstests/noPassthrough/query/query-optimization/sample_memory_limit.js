/**
 * Tests that sampling for the cost-based ranker respects the operation memory limit
 *
 * @tags: [
 *   # Requires featureFlagPersistentStats for persisted samples.
 *   featureFlagPersistentStats,
 * ]
 */

import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import * as PersistentSamplesUtils from "jstests/libs/query/persistent_samples_utils.js";

// The collection holds kNumDocs documents of kDocSizeBytes each, about 2MB in total, and every
// sample in this test is of the whole collection.
const kNumDocs = 2000;
const kDocSizeBytes = 1024;
const kSampleBytes = kNumDocs * kDocSizeBytes;

// Below the ~2MB sample.
const kBelowSampleLimitBytes = 1024 * 1024;
// Above the ~2MB sample, but below the sample along with the ~2MB of pages persisting it.
const kBelowSampleAndPagesLimitBytes = 3 * 1024 * 1024;

// A small sample size for a query, which an on-the-fly sample could satisfy under
// kBelowSampleLimitBytes.
const kSmallSampleSize = 50;

// Logged when a persisted sample cannot be loaded and the query falls back to on-the-fly sampling.
// Running out of memory must not fall back.
const kPersistentSampleFallbackWarningId = 12432806;

const conn = MongoRunner.runMongod({
    setParameter: {
        featureFlagPersistentStats: true,
        // The memory limit is only enforced when operation memory tracking is enabled.
        featureFlagQueryMemoryTracking: true,
        // Explicitly disable for variants that enable these: they would override the sampling
        // technique the sample is persisted with.
        internalQuerySamplingBySequentialScan: false,
        internalQuerySamplingByStrides: false,
        // Force every find through the cost-based ranker with sampling CE, so the planner samples.
        // Disable the plan cache so each command samples again.
        featureFlagCostBasedRanker: true,
        internalQueryFrameworkControl: "forceClassicEngine",
        internalQueryPlanRanker: "costBased",
        internalQueryCBRCEMode: "samplingCE",
        internalQueryDisablePlanCache: true,
    },
});
assert.neq(conn, null, "mongod failed to start");
const db = conn.getDB(jsTestName());

const collName = jsTestName();
const coll = db[collName];

const kCollectionData = Array.from({length: kNumDocs}, (_, i) =>
    PersistentSamplesUtils.makeDocOfSize(kDocSizeBytes, i),
);

// A filter on two indexed fields, so the planner has several candidate plans to rank with CE.
const kMultiIndexFilter = {_id: {$gte: kNumDocs}, pad: {$gte: "y"}};

let defaultMemoryLimit;
let defaultSamplingSizeOverride;
let defaultJoinPlanSamplingSize;

function setMemoryLimit(bytes) {
    assert.commandWorked(
        db.adminCommand({setParameter: 1, internalQueryMaxMemoryUsageBytesPerOperation: bytes}),
    );
}

function setQuerySampleSize(sampleSize) {
    assert.commandWorked(
        db.adminCommand({
            setParameter: 1,
            internalSamplingSizeOverride: sampleSize,
            internalJoinPlanSamplingSize: sampleSize,
        }),
    );
}

function createColl() {
    assert.commandWorked(db.createCollection(collName));
    assert.commandWorked(coll.insertMany(kCollectionData));
    assert.commandWorked(coll.createIndex({pad: 1}));
}

function assertLogsSampleMemoryLimitExceededOnce() {
    assert(
        checkLog.checkContainsWithCountJson(conn, 13839302, {}, 1),
        "sampling must log once that it exceeded the memory limit",
    );
}

// Runs analyze for a whole-collection sample and asserts it logs exceeding the memory limit, and
// still persists the sample.
function assertAnalyzeLogsMemoryLimitExceeded() {
    assert.commandWorked(db.adminCommand({clearLog: "global"}));
    assert.commandWorked(
        PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName, {sampleSize: kNumDocs}),
    );
    assertLogsSampleMemoryLimitExceededOnce();
    assert.eq(PersistentSamplesUtils.getSamplesColl(db).countDocuments({}), 1);
}

// Runs a find and asserts it logs exceeding the memory limit
function assertFindLogsMemoryLimitExceeded() {
    assert.commandWorked(db.adminCommand({clearLog: "global"}));
    assert.commandWorked(db.runCommand({find: collName, filter: kMultiIndexFilter}));
    assertLogsSampleMemoryLimitExceededOnce();
}

describe("sample memory limit", function () {
    before(function () {
        defaultMemoryLimit = assert.commandWorked(
            db.adminCommand({getParameter: 1, internalQueryMaxMemoryUsageBytesPerOperation: 1}),
        ).internalQueryMaxMemoryUsageBytesPerOperation;
        const sampleSizeKnobs = assert.commandWorked(
            db.adminCommand({
                getParameter: 1,
                internalSamplingSizeOverride: 1,
                internalJoinPlanSamplingSize: 1,
            }),
        );
        defaultSamplingSizeOverride = sampleSizeKnobs.internalSamplingSizeOverride;
        defaultJoinPlanSamplingSize = sampleSizeKnobs.internalJoinPlanSamplingSize;

        // Persisting a sample holds the sample and the pages built from it, each about kSampleBytes.
        assert.gt(
            defaultMemoryLimit,
            2 * kSampleBytes,
            "the default limit must fit a sample and its pages",
        );
    });

    after(function () {
        MongoRunner.stopMongod(conn);
    });

    afterEach(function () {
        setMemoryLimit(defaultMemoryLimit);
        assert.commandWorked(
            db.adminCommand({
                setParameter: 1,
                internalSamplingSizeOverride: defaultSamplingSizeOverride,
                internalJoinPlanSamplingSize: defaultJoinPlanSamplingSize,
            }),
        );
        coll.drop();
        PersistentSamplesUtils.dropSamplesColl(db);
    });

    it("analyze logs when the sample exceeds the limit", function () {
        createColl();
        setMemoryLimit(kBelowSampleLimitBytes);

        assertAnalyzeLogsMemoryLimitExceeded();
    });

    it("analyze logs when the sample and its pages exceed the limit", function () {
        createColl();
        setMemoryLimit(kBelowSampleAndPagesLimitBytes);

        assertAnalyzeLogsMemoryLimitExceeded();
    });

    it("a query logs when its persisted sample exceeds the limit", function () {
        createColl();
        assert.commandWorked(
            PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName, {sampleSize: kNumDocs}),
        );

        setQuerySampleSize(kSmallSampleSize);
        setMemoryLimit(kBelowSampleLimitBytes);

        assertFindLogsMemoryLimitExceeded();
    });

    it("a query logs when its on-the-fly sample exceeds the limit", function () {
        createColl();
        setQuerySampleSize(kNumDocs);
        setMemoryLimit(kBelowSampleLimitBytes);

        assertFindLogsMemoryLimitExceeded();
    });
});
