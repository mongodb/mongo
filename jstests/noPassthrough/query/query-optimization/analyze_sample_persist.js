/**
 * Tests that the analyze command with statType: "sample" persists a sample with the right
 * attributes.
 *
 * @tags: [
 *   # Requires featureFlagPersistentStats for persisted samples.
 *   featureFlagPersistentStats,
 *   uses_parallel_shell,
 * ]
 */

import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {getAnalyzeMetrics} from "jstests/libs/query/planning_metrics_utils.js";
import * as PersistentSamplesUtils from "jstests/libs/query/persistent_samples_utils.js";

const conn = MongoRunner.runMongod({
    setParameter: {
        featureFlagPersistentStats: true,
        // Explicitly disable for variants that enable this.
        internalQuerySamplingByStrides: false,
    },
});
const db = conn.getDB("test");

// For future schema changes, set this value differently depending on the FCV.
const expectedSchemaVersion = 1;

const collName = jsTestName();
const coll = db[collName];
const samplesColl = PersistentSamplesUtils.getSamplesColl(db);

const defaultSampleSize = PersistentSamplesUtils.defaultSampleSize(db);
const defaultPersistedSampleSize = PersistentSamplesUtils.expectedPersistedSampleSize(db);

function cleanup() {
    coll.drop();
    PersistentSamplesUtils.dropSamplesColl(db);
}

function insertDocs(n) {
    const docs = [];
    for (let i = 0; i < n; i++) {
        docs.push({a: i, b: "str" + i});
    }
    assert.commandWorked(coll.insertMany(docs));
}

// Returns how many persisted samples hit no write conflict and how many hit at least one.
function getWriteConflictCounts(histogramName = "writeConflicts") {
    const [noConflicts, ...someConflicts] = getAnalyzeMetrics(db).histograms[histogramName];
    return {
        none: Number(noConflicts.count),
        some: someConflicts.reduce((sum, bucket) => sum + Number(bucket.count), 0),
    };
}

const sourceDocFields = ["a", "b"];

// =============================================================================
// internalSamplingSizeOverride knob
// =============================================================================

// Collection (20) > sample size (10), so size == sample size exactly.
cleanup();
insertDocs(20);
{
    assert.commandWorked(
        PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName, {
            sampleSize: 10,
        }),
    );
    PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: "random",
        requestedSampleSize: 10,
        actualSampleSize: 10,
        expectedSchemaVersion: expectedSchemaVersion,
        expectedFields: sourceDocFields,
    });
}

// Sample size larger than collection: clamped to numRecords (20), so size == 20 exactly.
cleanup();
insertDocs(20);
{
    assert.commandWorked(
        PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName, {
            sampleSize: 100,
        }),
    );
    PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: "random",
        requestedSampleSize: 100,
        actualSampleSize: 20,
        expectedSchemaVersion: expectedSchemaVersion,
        expectedFields: sourceDocFields,
    });
}

// Re-running analyze with the same sample size upserts (replaces) the existing sample document,
// and createdAt is updated to a strictly later timestamp.
cleanup();
insertDocs(20);
{
    assert.commandWorked(
        PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName, {
            sampleSize: 10,
        }),
    );
    const uuid = PersistentSamplesUtils.getCollUUID(db, collName);
    const expectedId = PersistentSamplesUtils.getExpectedId(uuid, expectedSchemaVersion);
    const firstCreatedAt = PersistentSamplesUtils.getSampleDoc(samplesColl, expectedId)[
        PersistentSamplesUtils.sampleDocFieldNames.createdAtField
    ];

    // Re-running analyze against an already-clustered samples collection must replace the existing sample document.
    assert.commandWorked(
        PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName, {
            sampleSize: 10,
        }),
    );
    const secondPages = PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: "random",
        requestedSampleSize: 10,
        actualSampleSize: 10,
        expectedSchemaVersion: expectedSchemaVersion,
        expectedFields: sourceDocFields,
        expectedGenId: PersistentSamplesUtils.kFirstPersistentSampleGenId + 1,
    });
    assert.gt(
        secondPages[0][PersistentSamplesUtils.sampleDocFieldNames.createdAtField],
        firstCreatedAt,
        "timestamp should be later on second run of same analyze command",
    );
}

// Two concurrent analyze commands pick the same gen_id: the one that loses the race retries with
// the next gen_id.
cleanup();
insertDocs(20);
{
    const analyzeCmd = {analyze: collName, statType: "sample"};
    const expectedSample = {
        sampledCollName: collName,
        samplingMethod: "random",
        requestedSampleSize: defaultPersistedSampleSize,
        actualSampleSize: 20,
        expectedSchemaVersion: expectedSchemaVersion,
        expectedFields: sourceDocFields,
        expectedGenId: PersistentSamplesUtils.kFirstPersistentSampleGenId,
    };
    const writeConflictsBefore = getWriteConflictCounts();
    assert.commandWorked(PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName));
    assert.docEq(
        {none: writeConflictsBefore.none + 1, some: writeConflictsBefore.some},
        getWriteConflictCounts(),
        "an uncontended analyze should not hit a write conflict",
    );

    const fp = configureFailPoint(conn, "hangAfterFindingMaxPersistentSampleGenId");
    const startAnalyze = () =>
        startParallelShell(
            funWithArgs(
                async (dbName, cmd, expectedSample) => {
                    const {validatePersistentSample} = await import(
                        "jstests/libs/query/persistent_samples_utils.js"
                    );
                    const testDb = db.getSiblingDB(dbName);
                    validatePersistentSample(testDb, expectedSample);
                    assert.commandWorked(testDb.runCommand(cmd));
                },
                db.getName(),
                analyzeCmd,
                expectedSample,
            ),
            conn.port,
        );
    const awaitFirstAnalyze = startAnalyze();
    const awaitSecondAnalyze = startAnalyze();
    fp.wait({timesEntered: 2});
    fp.off();

    awaitFirstAnalyze();
    awaitSecondAnalyze();

    PersistentSamplesUtils.validatePersistentSample(db, {
        ...expectedSample,
        expectedGenId: PersistentSamplesUtils.kFirstPersistentSampleGenId + 2,
    });
    assert.docEq(
        {none: writeConflictsBefore.none + 2, some: writeConflictsBefore.some + 1},
        getWriteConflictCounts(),
        "only the analyze that lost the gen_id race should have hit a write conflict",
    );
}

// Two concurrent analyze commands pick the first gen_id when no generation has been persisted yet:
// the one that loses the race retries with the next gen_id.
cleanup();
insertDocs(20);
{
    const analyzeCmd = {analyze: collName, statType: "sample"};
    const writeConflictsBefore = getWriteConflictCounts();

    const fp = configureFailPoint(conn, "hangAfterFindingMaxPersistentSampleGenId");
    const startAnalyze = () =>
        startParallelShell(
            funWithArgs(
                async (dbName, cmd) => {
                    const {getCollUUID, getSampleLookupFilter, getSamplesColl} = await import(
                        "jstests/libs/query/persistent_samples_utils.js"
                    );
                    const testDb = db.getSiblingDB(dbName);
                    const filter = getSampleLookupFilter(getCollUUID(testDb, cmd.analyze));
                    assert.eq(
                        0,
                        getSamplesColl(testDb).find(filter).itcount(),
                        "expected no sample",
                        {filter},
                    );
                    assert.commandWorked(testDb.runCommand(cmd));
                },
                db.getName(),
                analyzeCmd,
            ),
            conn.port,
        );
    const awaitFirstAnalyze = startAnalyze();
    const awaitSecondAnalyze = startAnalyze();
    fp.wait({timesEntered: 2});
    fp.off();

    awaitFirstAnalyze();
    awaitSecondAnalyze();

    PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: "random",
        requestedSampleSize: defaultPersistedSampleSize,
        actualSampleSize: 20,
        expectedSchemaVersion: expectedSchemaVersion,
        expectedFields: sourceDocFields,
        expectedGenId: PersistentSamplesUtils.kFirstPersistentSampleGenId + 1,
    });
    assert.docEq(
        {none: writeConflictsBefore.none + 1, some: writeConflictsBefore.some + 1},
        getWriteConflictCounts(),
        "only the analyze that lost the gen_id race should have hit a write conflict",
    );
}

// Two concurrent analyze commands find the same previous generation: the one that deletes it last
// skips the pages that the other one already deleted.
cleanup();
insertDocs(20);
{
    const analyzeCmd = {analyze: collName, statType: "sample"};
    assert.commandWorked(PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName));
    const writeConflictsBefore = getWriteConflictCounts();
    const deleteWriteConflictsBefore = getWriteConflictCounts("deleteWriteConflicts");

    const startAnalyze = () =>
        startParallelShell(
            funWithArgs(
                (dbName, cmd) => {
                    assert.commandWorked(db.getSiblingDB(dbName).runCommand(cmd));
                },
                db.getName(),
                analyzeCmd,
            ),
            conn.port,
        );

    const hangBeforeDeleting = configureFailPoint(
        conn,
        "hangBeforeDeletingPreviousPersistentSampleGenerations",
    );
    const awaitFirstAnalyze = startAnalyze();
    hangBeforeDeleting.wait();

    const hangAfterFindingMaxGenId = configureFailPoint(
        conn,
        "hangAfterFindingMaxPersistentSampleGenId",
    );
    const awaitSecondAnalyze = startAnalyze();
    hangAfterFindingMaxGenId.wait();

    hangBeforeDeleting.off();
    awaitFirstAnalyze();
    hangAfterFindingMaxGenId.off();
    awaitSecondAnalyze();

    PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: "random",
        requestedSampleSize: defaultPersistedSampleSize,
        actualSampleSize: 20,
        expectedSchemaVersion: expectedSchemaVersion,
        expectedFields: sourceDocFields,
        expectedGenId: PersistentSamplesUtils.kFirstPersistentSampleGenId + 2,
    });
    assert.docEq(
        {none: writeConflictsBefore.none + 2, some: writeConflictsBefore.some},
        getWriteConflictCounts(),
        "neither analyze should have hit a write conflict writing its generation",
    );
    assert.docEq(
        {none: deleteWriteConflictsBefore.none + 2, some: deleteWriteConflictsBefore.some},
        getWriteConflictCounts("deleteWriteConflicts"),
        "neither analyze should have hit a write conflict deleting the previous generations",
    );
}

// Two concurrent analyze commands find the same previous generation, and one deletes a page after
// the other has read it but before the other deletes it: the other skips that page instead of
// persisting its whole sample again.
cleanup();
insertDocs(20);
{
    const analyzeCmd = {analyze: collName, statType: "sample"};
    assert.commandWorked(PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName));
    const writeConflictsBefore = getWriteConflictCounts();
    const deleteWriteConflictsBefore = getWriteConflictCounts("deleteWriteConflicts");

    const hangAfterFindingPageToDelete = configureFailPoint(
        conn,
        "hangAfterFindingPersistentSamplePageToDelete",
        {genId: PersistentSamplesUtils.kFirstPersistentSampleGenId + 1},
    );
    const awaitFirstAnalyze = startParallelShell(
        funWithArgs(
            (dbName, cmd) => {
                assert.commandWorked(db.getSiblingDB(dbName).runCommand(cmd));
            },
            db.getName(),
            analyzeCmd,
        ),
        conn.port,
    );
    hangAfterFindingPageToDelete.wait();

    assert.commandWorked(db.runCommand(analyzeCmd));

    hangAfterFindingPageToDelete.off();
    awaitFirstAnalyze();

    PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: "random",
        requestedSampleSize: defaultPersistedSampleSize,
        actualSampleSize: 20,
        expectedSchemaVersion: expectedSchemaVersion,
        expectedFields: sourceDocFields,
        expectedGenId: PersistentSamplesUtils.kFirstPersistentSampleGenId + 2,
    });
    assert.docEq(
        {none: writeConflictsBefore.none + 2, some: writeConflictsBefore.some},
        getWriteConflictCounts(),
        "neither analyze should have hit a write conflict writing its generation",
    );
    assert.docEq(
        {none: deleteWriteConflictsBefore.none + 1, some: deleteWriteConflictsBefore.some + 1},
        getWriteConflictCounts("deleteWriteConflicts"),
        "only the analyze whose delete lost the race should have hit a write conflict deleting",
    );
}

// Two concurrent analyze commands persist a multi-page sample, and one writes its whole generation
// after the other has written only its first page: both succeed, the overtaken generation is left
// without its first page, and the next analyze deletes it.
cleanup();
{
    const kNumDocs = 20;
    const kDocSize = 1024 * 1024;
    assert.commandWorked(
        coll.insertMany(
            Array.from({length: kNumDocs}, (_, i) =>
                PersistentSamplesUtils.makeDocOfSize(kDocSize, i),
            ),
        ),
    );
    const analyzeCmd = {analyze: collName, statType: "sample"};
    assert.commandWorked(db.runCommand(analyzeCmd));

    const uuid = PersistentSamplesUtils.getCollUUID(db, collName);
    const sampleFilter = PersistentSamplesUtils.getSampleLookupFilter(uuid, expectedSchemaVersion);
    const sampleIds = () =>
        samplesColl
            .find(sampleFilter, {_id: 1})
            .toArray()
            .map((page) => page._id);
    const numPages = sampleIds().length;
    assert.gte(numPages, 2, "expected the sample to span multiple pages", {numPages});
    const pageIds = (genId, firstPageNo) =>
        Array.from({length: numPages - firstPageNo}, (_, i) =>
            PersistentSamplesUtils.getExpectedId(
                uuid,
                expectedSchemaVersion,
                firstPageNo + i,
                genId,
            ),
        );

    const writeConflictsBefore = getWriteConflictCounts();
    const deleteWriteConflictsBefore = getWriteConflictCounts("deleteWriteConflicts");

    const hangAfterInsertingPage = configureFailPoint(
        conn,
        "hangAfterInsertingPersistentSamplePage",
        {
            genId: PersistentSamplesUtils.kFirstPersistentSampleGenId + 1,
        },
    );
    const awaitFirstAnalyze = startParallelShell(
        funWithArgs(
            (dbName, cmd) => {
                assert.commandWorked(db.getSiblingDB(dbName).runCommand(cmd));
            },
            db.getName(),
            analyzeCmd,
        ),
        conn.port,
    );
    hangAfterInsertingPage.wait();

    assert.commandWorked(db.runCommand(analyzeCmd));

    hangAfterInsertingPage.off();
    awaitFirstAnalyze();

    assert.sameMembers(
        sampleIds(),
        [
            ...pageIds(PersistentSamplesUtils.kFirstPersistentSampleGenId + 2, /*firstPageNo=*/ 0),
            ...pageIds(PersistentSamplesUtils.kFirstPersistentSampleGenId + 1, /*firstPageNo=*/ 1),
        ],
        "the last generation written should be complete and the overtaken one missing its first page",
    );

    assert.commandWorked(db.runCommand(analyzeCmd));
    PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: "random",
        requestedSampleSize: defaultPersistedSampleSize,
        actualSampleSize: kNumDocs,
        expectedSchemaVersion: expectedSchemaVersion,
        expectedFields: ["pad"],
        expectedNumPages: numPages,
        expectedGenId: PersistentSamplesUtils.kFirstPersistentSampleGenId + 3,
    });
    assert.docEq(
        {none: writeConflictsBefore.none + 3, some: writeConflictsBefore.some},
        getWriteConflictCounts(),
        "no analyze should have hit a write conflict writing its generation",
    );
    assert.docEq(
        {none: deleteWriteConflictsBefore.none + 3, some: deleteWriteConflictsBefore.some},
        getWriteConflictCounts("deleteWriteConflicts"),
        "no analyze should have hit a write conflict deleting the previous generations",
    );
}

// Analyze fails if the source collection is dropped and recreated before the sample is generated.
cleanup();
insertDocs(20);
{
    const fp = configureFailPoint(conn, "hangBeforeGeneratingSample");
    const awaitAnalyze = startParallelShell(
        funWithArgs(
            (dbName, collName) => {
                assert.commandFailedWithCode(
                    db.getSiblingDB(dbName).runCommand({analyze: collName, statType: "sample"}),
                    ErrorCodes.CollectionUUIDMismatch,
                );
            },
            db.getName(),
            collName,
        ),
        conn.port,
    );
    fp.wait();

    assert.commandWorked(db.runCommand({drop: collName}));
    assert.commandWorked(db.createCollection(collName));
    fp.off();

    awaitAnalyze();
    PersistentSamplesUtils.assertNoSamplesColl(db);
}

// Analyze fails if the source collection is dropped after the sample size is determined but before
// the sample is generated.
cleanup();
insertDocs(20);
{
    const fp = configureFailPoint(conn, "hangBeforeGeneratingSample");
    const awaitAnalyze = startParallelShell(
        funWithArgs(
            (dbName, collName) => {
                assert.commandFailedWithCode(
                    db.getSiblingDB(dbName).runCommand({analyze: collName, statType: "sample"}),
                    ErrorCodes.CollectionUUIDMismatch,
                );
            },
            db.getName(),
            collName,
        ),
        conn.port,
    );
    fp.wait();

    assert.commandWorked(db.runCommand({drop: collName}));
    fp.off();

    awaitAnalyze();
    PersistentSamplesUtils.assertNoSamplesColl(db);
}

// Sampling an empty collection produces a sample document with 0 docs
cleanup();
assert.commandWorked(db.createCollection(collName));
{
    assert.commandWorked(
        PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName, {
            sampleSize: 10,
        }),
    );
    PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: "random",
        requestedSampleSize: 10,
        actualSampleSize: 0,
        expectedSchemaVersion: expectedSchemaVersion,
    });
}

// Non-existent collection: analyze with statType: "sample" fails with a "collection not found"
// uassert
cleanup();
assert.commandFailedWithCode(
    db.runCommand({analyze: "no_such_coll", statType: "sample"}),
    13786900,
    "analyze on a non-existent collection should fail with 13786900",
);

// =============================================================================
// Default sample size
// =============================================================================

// Large collection (> default): sample size equals the calculated default, not clamped.
cleanup();
insertDocs(2000);
{
    assert.lt(
        defaultPersistedSampleSize,
        2000,
        "the collection size must exceed the default sample size",
    );
    assert.commandWorked(PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName));
    PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: "random",
        requestedSampleSize: defaultPersistedSampleSize,
        actualSampleSize: defaultPersistedSampleSize,
        expectedSchemaVersion: expectedSchemaVersion,
        expectedFields: sourceDocFields,
    });
}

// Small collection (< default): the actual sample size is clamped to numRecords, but the
// requested size is recorded in the persistent sample.
cleanup();
insertDocs(50);
{
    assert.commandWorked(PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName));
    PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: "random",
        requestedSampleSize: defaultPersistedSampleSize,
        actualSampleSize: 50,
        expectedSchemaVersion: expectedSchemaVersion,
        expectedFields: sourceDocFields,
    });
}

// =============================================================================
// internalSamplingSizeOverride knob
// =============================================================================

// The override knob takes precedence over the default size derived from
// samplingConfidenceInterval and samplingMarginOfError.
cleanup();
insertDocs(500);
{
    const overrideSize = 25;
    assert.neq(
        overrideSize,
        defaultSampleSize,
        "override size must differ from the derived default for this test to be meaningful",
    );
    assert.commandWorked(
        PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName, {
            sampleSize: overrideSize,
        }),
    );
    PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: "random",
        requestedSampleSize: overrideSize,
        actualSampleSize: overrideSize,
        expectedSchemaVersion: expectedSchemaVersion,
        expectedFields: sourceDocFields,
    });
}

// =============================================================================
// internalJoinPlanSamplingSize knob
// =============================================================================

// The persisted sample is sized to the larger of the CBR and join sample sizes, regardless of
// whether join optimization is enabled.
cleanup();
insertDocs(500);
let expectedGenId = PersistentSamplesUtils.kFirstPersistentSampleGenId;
for (const enableJoinOptimization of [true, false]) {
    for (const {cbrSampleSize, joinSampleSize, expectedSampleSize} of [
        {cbrSampleSize: 10, joinSampleSize: 25, expectedSampleSize: 25},
        {cbrSampleSize: 25, joinSampleSize: 10, expectedSampleSize: 25},
    ]) {
        assert.commandWorked(
            PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName, {
                sampleSize: cbrSampleSize,
                joinSampleSize,
                enableJoinOptimization,
                samplingMethod: "random",
            }),
        );
        PersistentSamplesUtils.validatePersistentSample(db, {
            sampledCollName: collName,
            samplingMethod: "random",
            requestedSampleSize: expectedSampleSize,
            actualSampleSize: expectedSampleSize,
            expectedSchemaVersion: expectedSchemaVersion,
            expectedFields: sourceDocFields,
            expectedGenId: expectedGenId++,
        });
    }
}

// Invalid statType values/types fail to parse.
cleanup();
insertDocs(20);
{
    // Unknown enum string for statType.
    assert.commandFailedWithCode(
        db.runCommand({analyze: collName, statType: "bogus"}),
        ErrorCodes.BadValue,
        "unknown statType should fail to parse",
    );
    // Wrong BSON type for statType (expects a string).
    assert.commandFailedWithCode(
        db.runCommand({analyze: collName, statType: 1}),
        ErrorCodes.TypeMismatch,
        "non-string statType should fail to parse",
    );
}

// =============================================================================
// sampleSize parameter is rejected with statType: "sample"
// =============================================================================

cleanup();
insertDocs(20);
{
    assert.commandFailedWithCode(
        db.runCommand({analyze: collName, statType: "sample", sampleSize: 10}),
        ErrorCodes.InvalidOptions,
        'analyze with statType: "sample" and sampleSize should fail with InvalidOptions',
    );
    assert.eq(
        0,
        samplesColl.countDocuments({}),
        "no sample should be persisted when analyze is rejected",
    );
}

// =============================================================================
// timeseries collection
// =============================================================================

// TODO SERVER-127022: Update this once samplingCE supports timeseries
// analyze should fail on a timeseries collection.
cleanup();
const tsCollName = jsTestName() + "_ts";
db[tsCollName].drop();
assert.commandWorked(db.createCollection(tsCollName, {timeseries: {timeField: "timestamp"}}));
assert.commandFailedWithCode(
    db.runCommand({analyze: tsCollName, statType: "sample"}),
    ErrorCodes.IllegalOperation,
    "analyze on a timeseries collection should fail with IllegalOperation",
);
db[tsCollName].drop();

// =============================================================================
// Test-only sampling modes override the default sampling method
// =============================================================================

// Enable internalQuerySamplingBySequentialScan
assert.commandWorked(
    db.adminCommand({setParameter: 1, internalQuerySamplingBySequentialScan: true}),
);

// Random sample when internalQuerySamplingBySequentialScan is enabled
cleanup();
insertDocs(20);
{
    const sampleSize = 10;
    assert.commandWorked(
        PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName, {
            sampleSize: sampleSize,
        }),
    );
    PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: "seqScan",
        requestedSampleSize: sampleSize,
        actualSampleSize: sampleSize,
        expectedSchemaVersion: expectedSchemaVersion,
        expectedFields: sourceDocFields,
    });
}

// Enable internalQuerySamplingByStrides
assert.commandWorked(db.adminCommand({setParameter: 1, internalQuerySamplingByStrides: true}));

// Random sample when both knobs are enabled (sequential scan overrides strides sampling)
cleanup();
insertDocs(20);
{
    const sampleSize = 10;
    assert.commandWorked(
        PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName, {
            sampleSize: sampleSize,
        }),
    );
    PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: "seqScan",
        requestedSampleSize: sampleSize,
        actualSampleSize: sampleSize,
        expectedSchemaVersion: expectedSchemaVersion,
        expectedFields: sourceDocFields,
    });
}

// Disable internalQuerySamplingBySequentialScan
assert.commandWorked(
    db.adminCommand({setParameter: 1, internalQuerySamplingBySequentialScan: false}),
);

// Random sample when internalQuerySamplingByStrides is enabled
cleanup();
insertDocs(20);
{
    const sampleSize = 10;
    assert.commandWorked(
        PersistentSamplesUtils.runAnalyzeSampleWithKnobs(db, collName, {
            sampleSize: sampleSize,
        }),
    );
    PersistentSamplesUtils.validatePersistentSample(db, {
        sampledCollName: collName,
        samplingMethod: "strides",
        requestedSampleSize: sampleSize,
        actualSampleSize: sampleSize,
        expectedSchemaVersion: expectedSchemaVersion,
        expectedFields: sourceDocFields,
    });
}

// Disable internalQuerySamplingByStrides
assert.commandWorked(db.adminCommand({setParameter: 1, internalQuerySamplingByStrides: false}));

MongoRunner.stopMongod(conn);

// =============================================================================
// featureFlagPersistentStats disabled
// =============================================================================

// When the feature flag is disabled, analyze with statType: "sample" fails with
// CommandNotSupported.
// Skip in environments where the flag is force-enabled for all mongods (e.g. all-feature-flags
// suites, or suites passing --additionalFeatureFlags=featureFlagPersistentStats):
// MongoRunner.runMongod() inherits such settings from TestData.setParameters, so the flag cannot
// be made to appear off.

// TODO SERVER-135439: Need to explicitly disable once the feature flag is enabled by default
const conn2 = MongoRunner.runMongod({}); // flag off by default
const db2 = conn2.getDB(jsTestName());
if (!FeatureFlagUtil.isEnabled(db2, "PersistentStats")) {
    assert.commandWorked(db2[collName].insert({a: 1}));
    assert.commandFailedWithCode(
        db2.runCommand({analyze: collName, statType: "sample"}),
        ErrorCodes.CommandNotSupported,
    );
}
MongoRunner.stopMongod(conn2);
