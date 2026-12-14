/**
 * Tests that a rollback node survives a resumable index build that fails to resume and then hits
 * ObjectIsBusy when its unfinished index is reset for the restart, and that the build restarts and
 * completes.
 *
 * @tags: [
 *   incompatible_with_gcov,
 *   incompatible_with_macos,
 *   requires_index_build_resumability,
 *   requires_majority_read_concern,
 *   requires_mongobridge,
 *   requires_persistence,
 *   requires_rollbacks,
 *   tsan_incompatible,
 * ]
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {RollbackResumableIndexBuildTest} from "jstests/replsets/libs/rollback_resumable_index_build.js";
import {RollbackTest} from "jstests/replsets/libs/rollback_test.js";

describe("rollback restarting an index build that hits ObjectIsBusy", function () {
    let rollbackTest;
    let originalPrimary;
    let crashWatcher;
    let stopCrashWatcher;

    before(function () {
        rollbackTest = new RollbackTest(jsTestName());
        originalPrimary = rollbackTest.getPrimary();

        // Fail fast if the rollback node crashes, rather than waiting on it until the harness
        // times out.
        const rst = rollbackTest.getTestFixture();
        const nodeId = rst.getNodeId(originalPrimary);
        const pid = (rst._useBridge ? rst._unbridgedNodes[nodeId] : rst.nodes[nodeId]).pid;
        stopCrashWatcher = new CountDownLatch(1);
        crashWatcher = new Thread(
            function (pidNumber, stopLatch) {
                const pid = NumberLong(pidNumber);
                let status = checkProgram(pid);
                while (status.alive && stopLatch.getCount() > 0) {
                    sleep(100);
                    status = checkProgram(pid);
                }
                if (stopLatch.getCount() === 0) {
                    return;
                }
                if (status.exitCode !== 0) {
                    jsTest.log.error("Rollback node exited abnormally", {
                        pid,
                        exitCode: status.exitCode,
                    });
                    quit(1);
                }
            },
            Number(pid),
            stopCrashWatcher,
        );
        crashWatcher.start();
    });

    after(function () {
        stopCrashWatcher.countDown();
        crashWatcher.join();
        rollbackTest.stop();
    });

    it("survives the failed restart and completes the build", function () {
        // Make the first resume succeed and the second fail, so one build thread is already
        // running when the other build's restart fails. Then fail the first index table drop that
        // the restart performs while resetting the unfinished index.
        const failSetUpResume = configureFailPoint(
            originalPrimary,
            "failSetUpResumeIndexBuild",
            {},
            {skip: 1},
        );
        const failDrop = configureFailPoint(
            originalPrimary,
            "WTDropEBUSY",
            {identPrefix: "index-"},
            {times: 1},
        );

        RollbackResumableIndexBuildTest.run(
            rollbackTest,
            "test",
            "",
            [
                {a: 1, b: 1},
                {a: 2, b: 2},
                {a: 3, b: 3},
            ],
            [[{a: 1}], [{b: 1}]],
            [{name: "hangIndexBuildDuringBulkLoadPhase", logIdWithIndexName: 4924400}],
            1, // rollbackStartFailPointsIteration
            [{name: "hangAfterSettingUpIndexBuild", logIdWithBuildUUID: 20387}],
            0, // rollbackEndFailPointsIteration
            ["hangDuringIndexBuildBulkLoadYield", "hangDuringIndexBuildBulkLoadYieldSecond"],
            ["bulk load"],
            // Which build restarts instead of resuming varies, so no phase-specific log can be
            // required for both. Completion is still checked by run().
            [{skippedPhaseLogID: 1}],
            [{a: 6}, {a: 7}],
        );

        failDrop.off();
        failSetUpResume.off();
    });
});
