/**
 * Tests that a resumable index build large enough to spill to disk during the collection scan
 * phase completes properly after being interrupted for rollback during the bulk load phase.
 *
 * @tags: [
 *   requires_index_build_resumability,
 *   requires_majority_read_concern,
 *   requires_mongobridge,
 *   requires_otel_build,
 *   requires_persistence,
 *   requires_rollbacks,
 *   # Each node holds ~100 MB of documents plus index build memory. Parallel copies of this test
 *   # (e.g. burn-in) exhaust memory on small hosts.
 *   resource_intensive,
 * ]
 */
import {RollbackResumableIndexBuildTest} from "jstests/replsets/libs/rollback_resumable_index_build.js";

const dbName = "test";

const numDocuments = 200;
const maxIndexBuildMemoryUsageMB = 50;

const rollbackTest = RollbackResumableIndexBuildTest.createRollbackTest(jsTestName());

// Insert enough data so that the collection scan spills to disk. Keep the size of each document
// small enough to report for validation, in case there are index inconsistencies.
const docs = [];
for (let i = 0; i < numDocuments; i++) {
    // Since most integers will take two or three bytes, almost all documents are at least 0.5 MB.
    docs.push({a: i.toString().repeat(1024 * 256)});
}

const runRollbackTo = function (rollbackEndFailPoint) {
    assert.commandWorked(
        rollbackTest.getPrimary().adminCommand({
            setParameter: 1,
            maxIndexBuildMemoryUsageMegabytes: maxIndexBuildMemoryUsageMB,
        }),
    );

    RollbackResumableIndexBuildTest.run(
        rollbackTest,
        dbName,
        "_large",
        docs,
        [[{a: 1}]],
        [{name: "hangIndexBuildDuringBulkLoadPhase", logIdWithIndexName: 4924400}],
        // Most documents are at least 0.5 MB, so the index build must have spilled to disk by this
        // point.
        maxIndexBuildMemoryUsageMB, // rollbackStartFailPointsIteration
        [rollbackEndFailPoint],
        1, // rollbackEndFailPointsIteration
        ["hangDuringIndexBuildBulkLoadYield"],
        ["bulk load"],
        [{skippedPhaseLogID: 20391}],
        [{a: 1}, {a: 2}],
    );
};

// Rollback to before the indexes begin to be built.
runRollbackTo({name: "hangAfterSettingUpIndexBuild", logIdWithBuildUUID: 20387});

// Rollback to earlier in the collection scan phase.
runRollbackTo({
    name: "hangIndexBuildDuringCollectionScanPhaseBeforeInsertion",
    logIdWithBuildUUID: 20386,
});

// Rollback to the bulk load phase.
runRollbackTo({name: "hangIndexBuildDuringBulkLoadPhaseSecond", logIdWithIndexName: 4924400});

rollbackTest.stop();
