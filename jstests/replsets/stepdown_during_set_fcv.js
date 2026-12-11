/**
 * Tests that a stepdown during the execution of the setFeatureCompatibilityVersion command causes
 * it to fail gracefully.
 *
 * @tags: [
 *    multiversion_incompatible
 * ]
 *
 */

import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {isDisagg} from "jstests/libs/oplog_truncation_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

function runTest(downgradeFCV) {
    // Explicitly make both members electable so DSC has a handoff target.
    const rst = new ReplSetTest({name: jsTestName(), nodes: [{}, {rsConfig: {priority: 1}}]});
    rst.startSet();
    rst.initiate(null, null, {initiateWithDefaultElectionTimeout: true});

    const originalPrimary = rst.getPrimary();
    const disagg = isDisagg(originalPrimary);

    // Start at latestFCV so the command under test performs a downgrade.
    assert.commandWorked(
        originalPrimary.adminCommand({setFeatureCompatibilityVersion: latestFCV, confirm: true}),
    );
    checkFCV(originalPrimary.getDB("admin"), latestFCV);

    const failpoint = configureFailPoint(originalPrimary, "hangBeforeUpdatingFcvDoc");

    jsTestLog(
        "Issue a setFeatureCompatibilityVersion command that will wait on the " +
            "hangBeforeUpdatingFcvDoc failpoint",
    );

    const parallelFn = `
    assert.commandFailedWithCode(
        db.adminCommand({setFeatureCompatibilityVersion: "${downgradeFCV}", confirm: true}),
        ErrorCodes.InterruptedDueToReplStateChange); `;

    const awaitShell = startParallelShell(parallelFn, originalPrimary.port);

    let newPrimary;
    try {
        failpoint.wait();

        jsTestLog("Stepping down the primary");
        if (disagg) {
            // Wait for a heartbeat with the standby's replication progress before the handoff.
            rst.awaitReplication();
            const heartbeat = configureFailPoint(
                originalPrimary,
                "primaryReceivedHeartbeatWithAppliedOpTime",
            );
            try {
                heartbeat.wait();
            } finally {
                heartbeat.off();
            }
            assert.commandWorked(
                originalPrimary.adminCommand({
                    replSetStepDown: 10 * 60,
                    secondaryCatchUpPeriodSecs: 60,
                }),
            );
            // The old primary sent replSetStepUp after the standby installed its checkpoint.
            checkLog.containsJson(originalPrimary, 13325415);
        } else {
            assert.commandWorked(
                originalPrimary.adminCommand({replSetStepDown: 10 * 60, force: 1}),
            );
        }
        rst.awaitSecondaryNodes(null, [originalPrimary]);
        rst.awaitNodesAgreeOnPrimary();
        newPrimary = rst.getPrimary();

        jsTestLog("Issue a setFeatureCompatibilityVersion command on the new primary");
        assert.commandWorked(
            newPrimary.adminCommand({setFeatureCompatibilityVersion: downgradeFCV, confirm: true}),
        );
        rst.awaitReplication();
    } finally {
        jsTestLog("Release the interrupted setFeatureCompatibilityVersion on the former primary");
        failpoint.off();
    }
    awaitShell();

    jsTestLog("Verify that both nodes are running with downgraded featureCompatibilityVersion");
    rst.awaitReplication();
    checkFCV(newPrimary.getDB("admin"), downgradeFCV);
    checkFCV(originalPrimary.getDB("admin"), downgradeFCV);

    rst.stopSet();
}

jsTestLog("Running test against lastLTSFCV");
runTest(lastLTSFCV);
if (lastLTSFCV !== lastContinuousFCV) {
    jsTestLog("Running test against lastContinuousFCV");
    runTest(lastContinuousFCV);
}
