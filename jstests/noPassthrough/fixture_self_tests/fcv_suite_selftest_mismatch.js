/**
 * Verifies that the FCV suite self-test fails explicitly when a running fixture's FCV differs from
 * the suite expectation, including simulated last-patch suites. On disaggregated storage this
 * covers the DSC last-patch path that reads the selected binary from TestData.lastPatchBinary.
 */
import {assertCurrentFCVMatchesSuite} from "jstests/libs/feature_compatibility_version.js";
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

describe("FCV suite self-test mismatch reporting", function () {
    let rst;
    let primary;
    let isDisaggregatedStorage;
    let savedTestData;

    before(function () {
        assert.neq(latestFCV, lastContinuousFCV, "The test needs two distinct FCVs");
        rst = new ReplSetTest({nodes: 2});
        rst.startSet();
        rst.initiate();
        primary = rst.getPrimary();
        const response = assert.commandWorkedOrFailedWithCode(
            primary.adminCommand({getParameter: 1, disaggregatedStorageEnabled: 1}),
            ErrorCodes.InvalidOptions,
        );
        isDisaggregatedStorage = response.ok === 1 && response.disaggregatedStorageEnabled === true;
    });

    after(function () {
        rst.stopSet();
    });

    beforeEach(function () {
        savedTestData = TestData;
    });

    afterEach(function () {
        TestData = savedTestData;
    });

    function setFCV(fcv) {
        assert.commandWorked(
            primary.adminCommand({setFeatureCompatibilityVersion: fcv, confirm: true}),
        );
        rst.awaitReplication();
    }

    function useSuite(overrides) {
        TestData = {...savedTestData, ...overrides};
        delete TestData.isRunningFCVUpgradeDowngradeSuite;
        delete TestData.useRandomBinVersionsWithinReplicaSet;
    }

    function assertMismatch(currentFCV, expectedFCV) {
        setFCV(currentFCV);
        const error = assert.throws(() => assertCurrentFCVMatchesSuite(primary));
        assert.includes(error.message, "The fixture FCV does not match the suite expectation");
        assert.eq(currentFCV, error.extraAttr.currentFCV, {extraAttr: error.extraAttr});
        assert.eq(expectedFCV, error.extraAttr.expectedFCV, {extraAttr: error.extraAttr});
        assert.eq(primary.host, error.extraAttr.host, {extraAttr: error.extraAttr});
        return error.extraAttr;
    }

    function assertMatch(fcv) {
        setFCV(fcv);
        assert(assertCurrentFCVMatchesSuite(primary));
    }

    it("reports a single-version fixture running at the wrong FCV", function () {
        useSuite({runAllFeatureFlagTests: true, multiversionBinVersion: "", mixedBinVersions: ""});
        const attr = assertMismatch(lastContinuousFCV, latestFCV);
        assert.eq(isDisaggregatedStorage, attr.isDisaggregatedStorage, {attr});
        assertMatch(latestFCV);
    });

    it("expects the selected binary's FCV in DSC last-patch suites with all feature flags", function () {
        if (!isDisaggregatedStorage) {
            jsTest.log.info("Skipping: DSC last-patch expectations need disaggregated storage");
            return;
        }
        // The shape after a version bump: the selected old binary is one release behind, so a
        // fixture at latest FCV (e.g. an old binary ignoring defaultStartupFCV) must fail.
        const lastPatchBinary = {
            version: `${lastContinuousFCV}.0-rc1`,
            binSuffix: lastContinuousFCV,
            fcv: lastContinuousFCV,
        };
        useSuite({
            multiversionBinVersion: "last-patch",
            mixedBinVersions: ["old", "new"],
            runAllFeatureFlagTests: true,
            lastPatchBinary,
        });
        const attr = assertMismatch(latestFCV, lastContinuousFCV);
        assert.eq(lastContinuousFCV, attr.selectedLastPatchFCV, {attr});
        assert.docEq(lastPatchBinary, attr.lastPatchBinary, {attr});
        assertMatch(lastContinuousFCV);
    });

    it("expects last-continuous in DSC last-patch suites without feature flags", function () {
        if (!isDisaggregatedStorage) {
            jsTest.log.info("Skipping: DSC last-patch expectations need disaggregated storage");
            return;
        }
        useSuite({
            multiversionBinVersion: "last-patch",
            mixedBinVersions: ["new", "old"],
            runAllFeatureFlagTests: false,
            lastPatchBinary: {version: `${latestFCV}.0-rc1`, binSuffix: latestFCV, fcv: latestFCV},
        });
        assertMismatch(latestFCV, lastContinuousFCV);
        assertMatch(lastContinuousFCV);
    });

    it("fails explicitly when a DSC last-patch selection is missing or failed", function () {
        if (!isDisaggregatedStorage) {
            jsTest.log.info("Skipping: DSC last-patch expectations need disaggregated storage");
            return;
        }
        setFCV(lastContinuousFCV);
        for (const lastPatchBinary of [null, {error: "Invalid last-patch metadata: missing"}]) {
            useSuite({
                multiversionBinVersion: "last-patch",
                mixedBinVersions: ["new", "old"],
                runAllFeatureFlagTests: true,
                lastPatchBinary,
            });
            const error = assert.throws(() => assertCurrentFCVMatchesSuite(primary));
            assert.includes(error.message, "Selected last-patch FCV is not supported");
            assert.docEq(lastPatchBinary, error.extraAttr.suite.lastPatchBinary, {
                extraAttr: error.extraAttr,
            });
        }
    });

    it("keeps the latest FCV expectation in ASC last-patch suites", function () {
        if (isDisaggregatedStorage) {
            jsTest.log.info("Skipping: ASC last-patch expectations need non-disaggregated storage");
            return;
        }
        useSuite({
            multiversionBinVersion: "last-patch",
            mixedBinVersions: ["new", "old"],
            runAllFeatureFlagTests: true,
            lastPatchBinary: null,
        });
        const attr = assertMismatch(lastContinuousFCV, latestFCV);
        assert.eq(undefined, attr.selectedLastPatchFCV, {attr});
        assertMatch(latestFCV);
    });
});
