/**
 * Tests that the analyze command with mode: "sample" sizes the sample it persists from the
 * 'persistentStatsConfig' collection option, set with create or collMod. A single sample serves
 * both the cost-based ranker and the join optimizer, so analyze persists the larger of the two
 * sizes they ask for; each size the option leaves unset falls back to its query knob.
 *
 * @tags: [
 *   # Requires featureFlagPersistentStats for persisted samples.
 *   featureFlagPersistentStats,
 *   # Requires featureFlagPersistentStatsCatalog for the 'persistentStatsConfig' option.
 *   featureFlagPersistentStatsCatalog,
 * ]
 */

import {after, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import * as PersistentSamplesUtils from "jstests/libs/query/persistent_samples_utils.js";

const kCbrKnobSize = 40;
const kJoinKnobSize = 60;

const conn = MongoRunner.runMongod({
    setParameter: {
        featureFlagPersistentStats: true,
        featureFlagPersistentStatsCatalog: true,
        internalSamplingSizeOverride: kCbrKnobSize,
        internalJoinPlanSamplingSize: kJoinKnobSize,
        internalQuerySamplingCEMethodForPersistentSamples: "random",
        // Explicitly disable for variants that enable these: they would override the sampling
        // technique the sample is persisted with.
        internalQuerySamplingBySequentialScan: false,
        internalQuerySamplingByStrides: false,
    },
});
assert.neq(conn, null, "mongod failed to start");
const db = conn.getDB(jsTestName());

const collName = jsTestName();
const otherCollName = collName + "_other";

const kSamplingMethod = "random";
const kSourceDocFields = ["a"];

const kNumDocs = 200;
const kTestCollectionData = Array.from({length: kNumDocs}, (_, i) => ({_id: i, a: i}));

const kSmallCbrSize = 25;
const kSmallJoinSize = 30;
const kLargeSize = 90;

function createColl(collName, persistentStatsConfig = undefined) {
    const options = persistentStatsConfig ? {persistentStatsConfig} : {};
    assert.commandWorked(db.createCollection(collName, options));
    assert.commandWorked(db[collName].insertMany(kTestCollectionData));
}

function setPersistentStatsConfig(collName, persistentStatsConfig) {
    assert.commandWorked(db.runCommand({collMod: collName, persistentStatsConfig}));
}

function assertAnalyzePersistsSampleOfSize(collName, expectedSampleSize, {expectedGenId} = {}) {
    const config = PersistentSamplesUtils.readPersistentStatsConfig(db, collName);
    assert.eq(
        expectedSampleSize,
        PersistentSamplesUtils.expectedPersistedSampleSize(db, config),
        "the expected sample size disagrees with the size implied by the configuration and knobs",
        {config},
    );

    assert.commandWorked(db.runCommand({analyze: collName, mode: "sample"}));
    PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: kSamplingMethod,
        requestedSampleSize: expectedSampleSize,
        // A sample larger than the collection is clamped to the documents available.
        actualSampleSize: Math.min(expectedSampleSize, kNumDocs),
        expectedFields: kSourceDocFields,
        expectedGenId: expectedGenId ?? PersistentSamplesUtils.kFirstPersistentSampleGenId,
    });
}

describe("analyze sample sizing from persistentStatsConfig", function () {
    before(function () {
        for (const size of [
            kSmallCbrSize,
            kSmallJoinSize,
            kLargeSize,
            kCbrKnobSize,
            kJoinKnobSize,
        ]) {
            assert.lt(size, kNumDocs, "every sample size must fit inside the collection", {size});
        }
        assert.lt(
            Math.max(kSmallCbrSize, kSmallJoinSize),
            Math.min(kCbrKnobSize, kJoinKnobSize),
            "the small configured sizes must sit below both knobs for this test to be meaningful",
        );
        assert.gt(
            kLargeSize,
            Math.max(kCbrKnobSize, kJoinKnobSize),
            "the large configured size must sit above both knobs for this test to be meaningful",
        );
        assert.neq(
            kCbrKnobSize,
            kJoinKnobSize,
            "CBR and Join knob sample sizes must be different for this test to be meaningful",
        );
    });

    after(function () {
        MongoRunner.stopMongod(conn);
    });

    beforeEach(function () {
        db[collName].drop();
        db[otherCollName].drop();
        PersistentSamplesUtils.dropSamplesColl(db);
    });

    it("falls back to the knobs when the collection has no configuration", function () {
        createColl(collName, /*persistentStatsConfig=*/ null);
        assert.eq(
            undefined,
            PersistentSamplesUtils.readPersistentStatsConfig(db, collName),
            "the collection should start without a configuration",
        );
        assertAnalyzePersistsSampleOfSize(collName, kJoinKnobSize);
    });

    it("takes both sizes from the configuration, ignoring the knobs", function () {
        createColl(collName);
        setPersistentStatsConfig(collName, {
            samples: {sampleSize: kSmallCbrSize, joinSampleSize: kLargeSize},
        });
        assertAnalyzePersistsSampleOfSize(collName, kLargeSize);

        setPersistentStatsConfig(collName, {
            samples: {sampleSize: kLargeSize, joinSampleSize: kSmallJoinSize},
        });
        assertAnalyzePersistsSampleOfSize(collName, kLargeSize, {
            expectedGenId: PersistentSamplesUtils.kFirstPersistentSampleGenId + 1,
        });
    });

    it("takes configured sizes that are smaller than both knobs", function () {
        createColl(collName);
        setPersistentStatsConfig(collName, {
            samples: {sampleSize: kSmallCbrSize, joinSampleSize: kSmallJoinSize},
        });
        assert.gt(kJoinKnobSize, kSmallJoinSize);
        assertAnalyzePersistsSampleOfSize(collName, kSmallJoinSize);
    });

    it("chooses the correct sample size when only the CBR size is configured", function () {
        createColl(collName);
        setPersistentStatsConfig(collName, {samples: {sampleSize: kLargeSize}});
        assertAnalyzePersistsSampleOfSize(collName, kLargeSize);

        setPersistentStatsConfig(collName, {samples: {sampleSize: kSmallCbrSize}});
        assertAnalyzePersistsSampleOfSize(collName, kJoinKnobSize, {
            expectedGenId: PersistentSamplesUtils.kFirstPersistentSampleGenId + 1,
        });
    });

    it("chooses the correct sample size when only the join size is configured", function () {
        createColl(collName);
        setPersistentStatsConfig(collName, {samples: {joinSampleSize: kLargeSize}});
        assertAnalyzePersistsSampleOfSize(collName, kLargeSize);

        setPersistentStatsConfig(collName, {samples: {joinSampleSize: kSmallJoinSize}});
        assertAnalyzePersistsSampleOfSize(collName, kCbrKnobSize, {
            expectedGenId: PersistentSamplesUtils.kFirstPersistentSampleGenId + 1,
        });
    });

    it("takes a configuration set at creation time", function () {
        createColl(collName, {samples: {sampleSize: kLargeSize, joinSampleSize: kSmallJoinSize}});
        assertAnalyzePersistsSampleOfSize(collName, kLargeSize);
    });

    it("falls back to the knobs once the configuration is removed", function () {
        createColl(collName, {
            samples: {sampleSize: kSmallCbrSize, joinSampleSize: kSmallJoinSize},
        });
        assertAnalyzePersistsSampleOfSize(collName, kSmallJoinSize);

        setPersistentStatsConfig(collName, {samples: {sampleSize: null, joinSampleSize: null}});
        assert.eq(
            undefined,
            PersistentSamplesUtils.readPersistentStatsConfig(db, collName),
            "removing both sample sizes should unset the configuration",
        );
        assertAnalyzePersistsSampleOfSize(collName, kJoinKnobSize, {
            expectedGenId: PersistentSamplesUtils.kFirstPersistentSampleGenId + 1,
        });
    });

    it("falls back to a knob once that one size is removed", function () {
        createColl(collName, {
            samples: {sampleSize: kSmallCbrSize, joinSampleSize: kSmallJoinSize},
        });
        assertAnalyzePersistsSampleOfSize(collName, kSmallJoinSize);

        // The CBR size goes back to its knob while the configured join size stays in effect.
        setPersistentStatsConfig(collName, {samples: {sampleSize: null}});
        assertAnalyzePersistsSampleOfSize(collName, kCbrKnobSize, {
            expectedGenId: PersistentSamplesUtils.kFirstPersistentSampleGenId + 1,
        });
    });

    it("applies the configuration only to the collection it was set on", function () {
        createColl(collName, {samples: {sampleSize: kLargeSize, joinSampleSize: kLargeSize}});
        createColl(otherCollName);

        assertAnalyzePersistsSampleOfSize(collName, kLargeSize);
        assertAnalyzePersistsSampleOfSize(otherCollName, kJoinKnobSize);
    });

    it("clamps a configured size larger than the collection", function () {
        const oversizedSample = kNumDocs * 2;
        createColl(collName, {samples: {sampleSize: oversizedSample}});
        // The whole collection is sampled, but the size asked for is what gets recorded.
        assertAnalyzePersistsSampleOfSize(collName, oversizedSample);
    });
});
