/**
 * Tests for execution control deprioritization exemptions.
 *
 * @tags: [
 *   # The test deploys replica sets with a execution control concurrency adjustment configured by
 *   # each test case, which should not be overwritten and expect to have 'throughputProbing' as
 *   # default.
 *   incompatible_with_execution_control_with_prioritization,
 *   # The test is flaky in slow variants when couting the number of deprioritizations.
 *   incompatible_with_windows_tls,
 * ]
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {
    getLowPriorityReadCount,
    getNormalPriorityFinishedCount,
    getSlowQueryLogAttrs,
    getTotalMarkedNonDeprioritizableCount,
    holdTicketsAfterAcquisition,
    insertTestDocuments,
    setExecutionControlDeprioritizationExemptions,
} from "jstests/noPassthrough/admission/execution_control/libs/execution_control_helper.js";

// Holds tickets for longer than the yield period used by these tests, so held admissions count
// towards the deprioritization threshold.
const kHoldTimeMS = 10;

function createAppConnection(host, appName) {
    return new Mongo(`mongodb://${host}/?appName=${appName}`);
}

/**
 * Runs an unbounded collection scan on `conn`, tagged with `comment`, while `node` holds the
 * scan's tickets for longer than the yield period.
 */
function runHeldCollectionScan(node, conn, comment) {
    const holdFp = holdTicketsAfterAcquisition(node, {holdTimeMS: kHoldTimeMS, comment});
    try {
        conn.getDB(jsTestName()).coll.find().hint({$natural: 1}).comment(comment).itcount();
    } finally {
        holdFp.off();
    }
}

function getDeprioritizationTestParams(exemptions = []) {
    return {
        executionControlDeprioritizationGate: true,
        executionControlHeuristicDeprioritization: true,
        executionControlBackgroundTasksDeprioritization: false,
        executionControlHeuristicNumAdmissionsDeprioritizeThreshold: 5,
        // Give each operation several admissions; the tests hold the relevant ones for longer than
        // the yield period so they count towards the deprioritization threshold.
        internalQueryExecYieldIterations: 5,
        internalQueryExecYieldPeriodMS: 5,
        executionControlApplicationDeprioritizationExemptions: {appNames: exemptions},
    };
}

describe("Execution control deprioritization exemptions", function () {
    describe("Get and set deprioritization exemptions", function () {
        let standalone;

        before(function () {
            standalone = MongoRunner.runMongod({
                setParameter: {
                    executionControlApplicationDeprioritizationExemptions: {
                        appNames: ["foo", "bar", "baz"],
                    },
                },
            });
        });

        after(function () {
            MongoRunner.stopMongod(standalone);
        });

        it("should get exemptions set at startup", function () {
            const res = assert.commandWorked(
                standalone.adminCommand({
                    getParameter: 1,
                    executionControlApplicationDeprioritizationExemptions: 1,
                }),
            );
            assert.eq(res.executionControlApplicationDeprioritizationExemptions, {
                appNames: ["foo", "bar", "baz"],
            });
        });

        it("should update exemptions at runtime", function () {
            assert.commandWorked(
                standalone.adminCommand({
                    setParameter: 1,
                    executionControlApplicationDeprioritizationExemptions: {
                        appNames: ["newFoo", "newBar"],
                    },
                }),
            );
            const res = assert.commandWorked(
                standalone.adminCommand({
                    getParameter: 1,
                    executionControlApplicationDeprioritizationExemptions: 1,
                }),
            );
            assert.eq(res.executionControlApplicationDeprioritizationExemptions, {
                appNames: ["newFoo", "newBar"],
            });
        });

        it("should clear exemptions when set to empty", function () {
            assert.commandWorked(
                standalone.adminCommand({
                    setParameter: 1,
                    executionControlApplicationDeprioritizationExemptions: {appNames: []},
                }),
            );
            const res = assert.commandWorked(
                standalone.adminCommand({
                    getParameter: 1,
                    executionControlApplicationDeprioritizationExemptions: 1,
                }),
            );
            assert.eq(res.executionControlApplicationDeprioritizationExemptions, {appNames: []});
        });
    });

    describe("Exemptions protect from deprioritization", function () {
        let replTest, primary, coll;
        const kNumDocs = 1000;
        const kExemptApp = "exemptApp";

        before(function () {
            replTest = new ReplSetTest({
                nodes: 1,
                nodeOptions: {setParameter: getDeprioritizationTestParams([kExemptApp]), slowms: 0},
            });
            replTest.startSet();
            replTest.initiate();
            primary = replTest.getPrimary();
            coll = primary.getDB(jsTestName()).coll;
            insertTestDocuments(coll, kNumDocs, {payloadSize: 256, includeRandomString: true});
            assert.commandWorked(coll.createIndex({payload: 1}));
        });

        after(function () {
            replTest.stopSet();
        });

        it("should NOT deprioritize exempt apps", function () {
            const initialLowPriority = getLowPriorityReadCount(primary);
            const initialMarkedNonDeprioritizable = getTotalMarkedNonDeprioritizableCount(primary);
            const conn = createAppConnection(primary.host, kExemptApp);
            runHeldCollectionScan(primary, conn, "exemptAppScan");
            assert.eq(getLowPriorityReadCount(primary), initialLowPriority);
            const findAttrs = getSlowQueryLogAttrs(primary, {
                commandName: "find",
                comment: "exemptAppScan",
            });
            assert.eq(findAttrs.priorityLowered, false);
            assert.eq(findAttrs.wasMarkedNonDeprioritizable, true);
            assert.gt(
                getTotalMarkedNonDeprioritizableCount(primary),
                initialMarkedNonDeprioritizable,
            );
        });

        it("should deprioritize non-exempt apps", function () {
            const initialLowPriority = getLowPriorityReadCount(primary);
            const conn = createAppConnection(primary.host, "nonExemptApp");
            runHeldCollectionScan(primary, conn, "nonExemptAppScan");
            assert.gt(getLowPriorityReadCount(primary), initialLowPriority);
            const findAttrs = getSlowQueryLogAttrs(primary, {
                commandName: "find",
                comment: "nonExemptAppScan",
            });
            assert.eq(findAttrs.priorityLowered, true);
            assert.eq(findAttrs.wasMarkedNonDeprioritizable, false);
        });

        it("should handle runtime exemption changes", function () {
            const appName = "dynamicExemptApp";

            // Initially NOT exempt - should be deprioritized.
            let conn = createAppConnection(primary.host, appName);
            const before1 = getLowPriorityReadCount(primary);
            runHeldCollectionScan(primary, conn, "dynamicExemptAppScanBefore");
            assert.gt(getLowPriorityReadCount(primary), before1);
            const findAttrsBefore = getSlowQueryLogAttrs(primary, {
                commandName: "find",
                comment: "dynamicExemptAppScanBefore",
            });
            assert.eq(findAttrsBefore.priorityLowered, true);
            assert.eq(findAttrsBefore.wasMarkedNonDeprioritizable, false);

            // Add to exemptions.
            setExecutionControlDeprioritizationExemptions(primary, [kExemptApp, appName]);

            // New connection should be exempt.
            conn = createAppConnection(primary.host, appName);
            const before2 = getLowPriorityReadCount(primary);
            const initialMarkedNonDeprioritizable2 = getTotalMarkedNonDeprioritizableCount(primary);
            runHeldCollectionScan(primary, conn, "dynamicExemptAppScanAfter");
            assert.eq(getLowPriorityReadCount(primary), before2);
            const findAttrsAfter = getSlowQueryLogAttrs(primary, {
                commandName: "find",
                comment: "dynamicExemptAppScanAfter",
            });
            assert.eq(findAttrsAfter.priorityLowered, false);
            assert.eq(findAttrsAfter.wasMarkedNonDeprioritizable, true);
            assert.gt(
                getTotalMarkedNonDeprioritizableCount(primary),
                initialMarkedNonDeprioritizable2,
            );
        });

        it("should apply exemption change mid-operation: non-exempt to exempt", function () {
            const kFailPoint = "setYieldAllLocksHang";
            const appName = "midOpExemptTest";
            const comment = "midOpExemptTestComment";

            setExecutionControlDeprioritizationExemptions(primary, [kExemptApp]);
            const initialLowPriority = getLowPriorityReadCount(primary);
            const initialMarkedNonDeprioritizable = getTotalMarkedNonDeprioritizableCount(primary);

            assert.commandWorked(
                primary.adminCommand({
                    configureFailPoint: kFailPoint,
                    mode: {skip: 10},
                    data: {namespace: coll.getFullName()},
                }),
            );

            const holdFp = holdTicketsAfterAcquisition(primary, {holdTimeMS: kHoldTimeMS, comment});
            let numCurrentOpPolls = 0;
            let waitForShell;
            try {
                waitForShell = startParallelShell(
                    `
                    const conn = new Mongo("mongodb://${primary.host}/?appName=${appName}");
                    conn.getDB("${jsTestName()}").coll.find().hint({$natural: 1}).comment("${comment}").itcount();
                `,
                    primary.port,
                );

                // Wait for deprioritization.
                assert.soon(() => getLowPriorityReadCount(primary) > initialLowPriority);

                // Wait for failpoint. Each $currentOp aggregate is itself marked
                // non-deprioritizable, so count them.
                let findOp;
                assert.soon(() => {
                    numCurrentOpPolls++;
                    const ops = primary
                        .getDB("admin")
                        .aggregate([
                            {$currentOp: {allUsers: true, localOps: true}},
                            {$match: {numYields: {$gt: 10}, "command.comment": comment}},
                        ])
                        .toArray();
                    findOp = ops[0];
                    return ops.length > 0;
                });
                // The find isn't exempt yet, so it has been deprioritized but not marked
                // non-deprioritizable.
                assert.eq(findOp.priorityLowered, true, "find was not deprioritized", {findOp});
                assert.eq(findOp.wasMarkedNonDeprioritizable, false, "find was marked too early", {
                    findOp,
                });

                // Add exemption mid-operation.
                setExecutionControlDeprioritizationExemptions(primary, [kExemptApp, appName]);
            } finally {
                assert.commandWorked(
                    primary.adminCommand({configureFailPoint: kFailPoint, mode: "off"}),
                );
                if (waitForShell) waitForShell();
                holdFp.off();
                assert.gt(
                    getTotalMarkedNonDeprioritizableCount(primary),
                    initialMarkedNonDeprioritizable + numCurrentOpPolls,
                );
            }

            // The find stays reported as deprioritized after becoming exempt.
            const findAttrs = getSlowQueryLogAttrs(primary, {commandName: "find", comment});
            assert.eq(findAttrs.priorityLowered, true);
            assert.eq(findAttrs.wasMarkedNonDeprioritizable, true);
        });

        it("should apply exemption change mid-operation: exempt to non-exempt", function () {
            const kFailPoint = "setYieldAllLocksHang";
            const appName = "midOpRemoveExemptTest";
            const comment = "midOpRemoveExemptTestComment";

            setExecutionControlDeprioritizationExemptions(primary, [kExemptApp, appName]);
            const initialLowPriority = getLowPriorityReadCount(primary);
            const initialMarkedNonDeprioritizable = getTotalMarkedNonDeprioritizableCount(primary);

            assert.commandWorked(
                primary.adminCommand({
                    configureFailPoint: kFailPoint,
                    mode: {skip: 10},
                    data: {namespace: coll.getFullName()},
                }),
            );

            const holdFp = holdTicketsAfterAcquisition(primary, {holdTimeMS: kHoldTimeMS, comment});
            let numCurrentOpPolls = 0;
            let waitForShell;
            let midOpLowPriority;
            try {
                waitForShell = startParallelShell(
                    `
                    const conn = new Mongo("mongodb://${primary.host}/?appName=${appName}");
                    conn.getDB("${jsTestName()}").coll.find().hint({$natural: 1}).comment("${comment}").itcount();
                `,
                    primary.port,
                );

                // Wait for failpoint. Each $currentOp aggregate is itself marked
                // non-deprioritizable, so count them.
                let findOp;
                assert.soon(() => {
                    numCurrentOpPolls++;
                    const ops = primary
                        .getDB("admin")
                        .aggregate([
                            {$currentOp: {allUsers: true, localOps: true}},
                            {$match: {numYields: {$gt: 10}, "command.comment": comment}},
                        ])
                        .toArray();
                    findOp = ops[0];
                    return ops.length > 0;
                });

                // Should NOT be deprioritized (exempt).
                midOpLowPriority = getLowPriorityReadCount(primary);
                assert.eq(midOpLowPriority, initialLowPriority);
                assert.eq(findOp.priorityLowered, false, "exempt find was deprioritized", {findOp});
                assert.eq(findOp.wasMarkedNonDeprioritizable, true, "exempt find was not marked", {
                    findOp,
                });

                // Remove exemption mid-operation.
                setExecutionControlDeprioritizationExemptions(primary, [kExemptApp]);
            } finally {
                assert.commandWorked(
                    primary.adminCommand({configureFailPoint: kFailPoint, mode: "off"}),
                );
                if (waitForShell) waitForShell();
                holdFp.off();
            }

            // After removing exemption, subsequent yields should deprioritize.
            assert.gt(getLowPriorityReadCount(primary), midOpLowPriority);
            // Since we were exempt before, the operation will be considered marked non-deprioritizable.
            const findAttrs = getSlowQueryLogAttrs(primary, {commandName: "find", comment});
            assert.eq(findAttrs.priorityLowered, true);
            assert.eq(findAttrs.wasMarkedNonDeprioritizable, true);
            assert.gt(
                getTotalMarkedNonDeprioritizableCount(primary),
                initialMarkedNonDeprioritizable + numCurrentOpPolls,
            );
        });

        it("should exempt operations matching app name prefix", function () {
            setExecutionControlDeprioritizationExemptions(primary, [kExemptApp, "testPrefix"]);
            const initialLowPriority = getLowPriorityReadCount(primary);
            const initialMarkedNonDeprioritizable = getTotalMarkedNonDeprioritizableCount(primary);
            const conn = createAppConnection(primary.host, "testPrefixApp1");
            runHeldCollectionScan(primary, conn, "prefixExemptAppScan");
            assert.eq(getLowPriorityReadCount(primary), initialLowPriority);
            const findAttrs = getSlowQueryLogAttrs(primary, {
                commandName: "find",
                comment: "prefixExemptAppScan",
            });
            assert.eq(findAttrs.priorityLowered, false);
            assert.eq(findAttrs.wasMarkedNonDeprioritizable, true);
            assert.gt(
                getTotalMarkedNonDeprioritizableCount(primary),
                initialMarkedNonDeprioritizable,
            );
        });

        it("should still use normal priority tickets for exempt apps", function () {
            const initialNormal = getNormalPriorityFinishedCount(primary);
            const conn = createAppConnection(primary.host, kExemptApp);
            for (let i = 0; i < 10; i++) {
                conn.getDB(jsTestName()).coll.find({_id: i}).itcount();
            }
            assert.gt(getNormalPriorityFinishedCount(primary), initialNormal);
        });
    });

    describe("Initial sync deprioritization", function () {
        const kNumDocs = 5000;
        // Initial sync clones collections over a connection with this application name. The tests
        // only hold that connection's tickets, so it is the one the exemptions need to cover.
        const kInitialSyncClonerAppName = "InitialSyncCloner";
        const kInitialSyncExemptions = [
            kInitialSyncClonerAppName,
            "NetworkInterfaceTL",
            "OplogFetcher",
            "MongoDB Internal Client",
        ];
        let replTest;

        before(function () {
            replTest = new ReplSetTest({
                nodes: 1,
                nodeOptions: {setParameter: getDeprioritizationTestParams()},
            });
            replTest.startSet();
            replTest.initiate();
        });

        after(function () {
            if (replTest) replTest.stopSet();
        });

        it("should deprioritize initial sync WITHOUT replication exemptions", function () {
            const primary = replTest.getPrimary();
            insertTestDocuments(primary.getDB(jsTestName()).coll, kNumDocs, {payloadSize: 256});

            const beforeLowPriority = getLowPriorityReadCount(primary);
            const holdFp = holdTicketsAfterAcquisition(primary, {
                holdTimeMS: kHoldTimeMS,
                appName: kInitialSyncClonerAppName,
            });
            let newNode;
            try {
                newNode = replTest.add();
                replTest.reInitiate();
                replTest.awaitSecondaryNodes();
                replTest.waitForAllNewlyAddedRemovals();
            } finally {
                holdFp.off();
            }

            assert.eq(newNode.getDB(jsTestName()).coll.countDocuments({}), kNumDocs);
            const afterLowPriority = getLowPriorityReadCount(primary);
            assert.gt(
                afterLowPriority,
                beforeLowPriority,
                "Initial sync should be deprioritized without replication exemptions",
            );
        });

        it("should NOT deprioritize initial sync WITH replication exemptions", function () {
            const primary = replTest.getPrimary();
            setExecutionControlDeprioritizationExemptions(primary, kInitialSyncExemptions);
            insertTestDocuments(primary.getDB(jsTestName()).coll, kNumDocs, {
                payloadSize: 256,
                startId: kNumDocs,
            });

            const beforeLowPriority = getLowPriorityReadCount(primary);
            const holdFp = holdTicketsAfterAcquisition(primary, {
                holdTimeMS: kHoldTimeMS,
                appName: kInitialSyncClonerAppName,
            });
            let newNode;
            try {
                newNode = replTest.add();
                replTest.reInitiate();
                replTest.awaitSecondaryNodes();
                replTest.waitForAllNewlyAddedRemovals();
            } finally {
                holdFp.off();
            }

            assert.eq(newNode.getDB(jsTestName()).coll.countDocuments({}), 2 * kNumDocs);
            const afterLowPriority = getLowPriorityReadCount(primary);
            assert.eq(
                afterLowPriority,
                beforeLowPriority,
                "Initial sync should NOT be deprioritized with replication exemptions",
            );
        });
    });
});
