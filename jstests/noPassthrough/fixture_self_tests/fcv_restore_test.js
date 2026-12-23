/**
 * Tests that restoreFCV brings a replica set back to a steady FCV from any FCV, including after
 * an interrupted upgrade or downgrade.
 */
import {restoreFCV} from "jstests/concurrency/fsm_workload_helpers/fcv/restore_fcv.js";
import {withFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {setFCVWithRetryOnBackgroundOpInProgress} from "jstests/libs/set_fcv_helpers.js";

describe("restoreFCV", function () {
    // lastLTS and lastContinuous can be the same version. When they differ, this also covers
    // restoring between two distinct lower FCVs.
    const fcvs = [...new Set([lastLTSFCV, lastContinuousFCV, latestFCV])];
    const lowerFCVs = fcvs.filter((fcv) => fcv !== latestFCV);
    // Stop a transition at its start, during metadata cleanup, and just before it completes.
    const failpoints = [
        "failAfterReachingTransitioningState",
        "failTransitionDuringIsCleaningServerMetadata",
        "failBeforeUpdatingFcvDoc",
    ];

    before(function () {
        this.rst = new ReplSetTest({nodes: 1});
        this.rst.startSet();
        this.rst.initiate();
        this.primary = this.rst.getPrimary();
        this.db = this.primary.getDB("test");
        this.admin = this.primary.getDB("admin");
        this.setFCV = (fcv) =>
            this.admin.runCommand({setFeatureCompatibilityVersion: fcv, confirm: true});
    });

    after(function () {
        this.rst.stopSet();
    });

    beforeEach(function () {
        setFCVWithRetryOnBackgroundOpInProgress(this.primary, latestFCV);
        checkFCV(this.admin, latestFCV);
    });

    for (const original of fcvs) {
        for (const current of fcvs) {
            it(`restores ${original} from ${current}`, function () {
                assert.commandWorked(this.setFCV(current));
                restoreFCV(this.db, original);
                checkFCV(this.admin, original);
            });
        }

        const transitions = lowerFCVs.flatMap((lower) => [
            [lower, latestFCV],
            [latestFCV, lower],
        ]);
        for (const [from, to] of transitions) {
            for (const failpoint of failpoints) {
                it(`restores ${original} after ${from} -> ${to} stops at ${failpoint}`, function () {
                    assert.commandWorked(this.setFCV(from));
                    withFailPoint(this.primary, failpoint, () =>
                        assert.commandFailed(this.setFCV(to)),
                    );
                    restoreFCV(this.db, original);
                    checkFCV(this.admin, original);
                });
            }
        }
    }

    it("surfaces an unexpected setFCV failure", function () {
        assert.commandWorked(this.setFCV(lastLTSFCV));
        withFailPoint(this.primary, "failUpgrading", () => {
            const error = assert.throws(() => restoreFCV(this.db, latestFCV));
            assert.eq(549180, error.code);
        });
    });
});
