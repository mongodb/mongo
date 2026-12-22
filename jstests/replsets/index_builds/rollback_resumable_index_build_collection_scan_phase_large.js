/**
 * Tests that a resumable index build large enough to spill to disk during the collection scan
 * phase completes properly after being interrupted for rollback during the collection scan phase.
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

const runRollbackTo = function (
    rollbackEndFailPointName,
    rollbackEndFailPointLogIdWithBuildUUID,
    locksYieldedFailPointName,
) {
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
        [
            {
                name: "hangIndexBuildDuringCollectionScanPhaseBeforeInsertion",
                logIdWithBuildUUID: 20386,
            },
        ],
        // Most documents are at least 0.5 MB, so the index build must have spilled to disk by this
        // point.
        maxIndexBuildMemoryUsageMB, // rollbackStartFailPointsIteration
        [
            {
                name: rollbackEndFailPointName,
                logIdWithBuildUUID: rollbackEndFailPointLogIdWithBuildUUID,
            },
        ],
        1, // rollbackEndFailPointsIteration
        [locksYieldedFailPointName],
        ["collection scan"],
        // The collection scan will scan one additional document past the point specified above due
        // to locks needing to be yielded before the rollback can occur. Thus, we subtract 1 from
        // the difference.
        [{numScannedAfterResume: numDocuments - maxIndexBuildMemoryUsageMB - 1}],
        [{a: 1}, {a: 2}],
    );
};

// Use distinct yield failpoints: re-arming one before a released thread leaves pauseWhileSet makes
// that thread block again.
// Rollback to before the index begins to be built.
runRollbackTo("hangAfterSettingUpIndexBuild", 20387, "setYieldAllLocksHang");

// Rollback to earlier in the collection scan phase.
runRollbackTo(
    "hangIndexBuildDuringCollectionScanPhaseAfterInsertion",
    20386,
    "setYieldAllLocksHangSecond",
);

rollbackTest.stop();
