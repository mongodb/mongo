/**
 * Utility function for working with cluster Feature Compatibilty Version.
 */
import {isMongos} from "jstests/concurrency/fsm_workload_helpers/server_types.js";
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";

function getAdminDB(conn) {
    return typeof conn.getDB === "function" ? conn.getDB("admin") : conn.getSiblingDB("admin");
}

function getFCVDocument(conn) {
    return getAdminDB(conn)["system.version"].findOne({_id: "featureCompatibilityVersion"});
}

export function getCurrentFCV(conn) {
    const FCVDoc = getFCVDocument(conn);
    assert(FCVDoc, "Failed to retrieve FCV document");
    return FCVDoc.version;
}

/**
 * Returns the FCV used for the last stable binary version.
 *
 * TODO (SERVER-133737): Return the distinct last stable FCV once it is exposed to JavaScript tests.
 */
export function getLastStableFCV() {
    return lastContinuousFCV;
}

function getMultiversionBinVersion() {
    return (
        TestData.multiversionBinVersion ||
        TestData.useRandomBinVersionsWithinReplicaSet ||
        (typeof jsTest !== "undefined" && jsTest.options().useRandomBinVersionsWithinReplicaSet)
    );
}

/**
 * Returns the FCV pinned by last-lts or last-continuous, or undefined for other modes.
 */
function getMultiversionFCV(multiversionBinVersion, fcvs) {
    if (multiversionBinVersion === "last-lts") {
        return fcvs.lastLTS;
    }
    if (multiversionBinVersion === "last-continuous") {
        return fcvs.lastContinuous;
    }
    return undefined;
}

/**
 * Returns a direct mongod connection when needed for server parameters unavailable through mongos.
 * FCV is read from the fixture's main connection because setFCV and addShard replicate it cluster-wide.
 */
function getMongodConn(conn) {
    if (!isMongos(conn.getDB("admin"))) {
        return conn;
    }

    // Use the config server and retry connection establishment during stepdown/terminate
    // passthroughs. Existing runCommand overrides retry subsequent network errors.
    const connString = FixtureHelpers.getConfigServerConnString(conn.getDB("admin"));
    return retryOnRetryableError(() => {
        return new Mongo(connString, undefined /* encryptedDBClientCallback */, {gRPC: false});
    });
}

function isDisaggregatedStorageEnabled(conn) {
    const response = assert.commandWorkedOrFailedWithCode(
        getMongodConn(conn).getDB("admin").runCommand({
            getParameter: 1,
            disaggregatedStorageEnabled: 1,
        }),
        ErrorCodes.InvalidOptions,
    );
    return response.ok === 1 && response.disaggregatedStorageEnabled === true;
}

function shouldSkipSuiteFCVCheck() {
    // FCV upgrade/downgrade suites intentionally change FCV while tests are running.
    return Boolean(TestData.isRunningFCVUpgradeDowngradeSuite);
}

/**
 * Returns the FCV a suite expects, derived from the suite mode and, for DSC last-patch suites,
 * the selected old binary's FCV. It is independent of the FCV the fixture chose:
 * - DSC last-patch, all feature flags: the highest common FCV, i.e. the selected binary's FCV.
 * - DSC last-patch, no feature flags: last-continuous when the selected binary supports it,
 *   otherwise last-LTS (see MultiversionService.get_supported_fcv_for_last_patch_bin).
 * Pure: 'suite' and 'fcvs' carry every input, so tests can use synthetic versions.
 */
export function computeExpectedSuiteFCV(suite, fcvs) {
    const multiversionFCV = getMultiversionFCV(suite.multiversionBinVersion, fcvs);
    if (multiversionFCV !== undefined) {
        return multiversionFCV;
    }
    assert(
        !suite.mixedBinVersions || suite.multiversionBinVersion === "last-patch",
        "Cannot determine expected FCV for a multiversion suite",
        suite,
    );

    if (suite.isDisaggregatedStorage) {
        if (suite.multiversionBinVersion === "last-patch") {
            const selected = suite.selectedLastPatchFCV;
            assert(
                [fcvs.lastLTS, fcvs.lastContinuous, fcvs.latest].includes(selected),
                "Selected last-patch FCV is not supported by the build under test",
                {suite, fcvs},
            );
            if (suite.runAllFeatureFlagTests) {
                return selected;
            }
            return MongoRunner.compareBinVersions(selected, fcvs.lastContinuous) >= 0
                ? fcvs.lastContinuous
                : fcvs.lastLTS;
        }
        return suite.runAllFeatureFlagTests ? fcvs.latest : fcvs.lastStable;
    }
    // ASC last-patch selects a release of the current series, so it shares the
    // single-version expectation and does not depend on the published selection.
    return fcvs.latest;
}

function getSuiteFCVs() {
    return {
        latest: latestFCV,
        lastContinuous: lastContinuousFCV,
        lastLTS: lastLTSFCV,
        lastStable: getLastStableFCV(),
    };
}

/**
 * Gathers the inputs for computeExpectedSuiteFCV. The storage mode is queried only when the
 * expectation depends on it, and the selected binary is read only for DSC last-patch suites.
 * TestData.lastPatchBinary is published by resmoke as {version, binSuffix, fcv}, null, or
 * {error}; anything without a supported 'fcv' fails in computeExpectedSuiteFCV, and the raw
 * selection is kept in 'suite' for the diagnostics.
 */
function getSuiteFCVInputs(conn) {
    const multiversionBinVersion = getMultiversionBinVersion();
    const suite = {
        multiversionBinVersion,
        mixedBinVersions: TestData.mixedBinVersions,
        runAllFeatureFlagTests: TestData.runAllFeatureFlagTests,
    };
    if (
        getMultiversionFCV(multiversionBinVersion, getSuiteFCVs()) === undefined &&
        (!suite.mixedBinVersions || multiversionBinVersion === "last-patch")
    ) {
        suite.isDisaggregatedStorage = isDisaggregatedStorageEnabled(conn);
        if (suite.isDisaggregatedStorage && multiversionBinVersion === "last-patch") {
            suite.lastPatchBinary = TestData.lastPatchBinary;
            suite.selectedLastPatchFCV = TestData.lastPatchBinary?.fcv;
        }
    }
    return suite;
}

/**
 * Asserts that the fixture has the FCV expected by the current suite.
 *
 * 'conn' must be a Mongo connection to the fixture (e.g. db.getMongo(), rst.getPrimary(), st.s).
 * FCV changes are replicated across the fixture, so it is sufficient to read the FCV from the
 * fixture's main connection.
 *
 * Returns false for FCV upgrade/downgrade suites that change FCV in the background.
 */
export function assertCurrentFCVMatchesSuite(conn) {
    if (shouldSkipSuiteFCVCheck()) {
        jsTest.log.info("Skipping FCV suite self-test", {
            isRunningFCVUpgradeDowngradeSuite: Boolean(TestData.isRunningFCVUpgradeDowngradeSuite),
            multiversionBinVersion: getMultiversionBinVersion(),
        });
        return false;
    }

    const currentFCV = getCurrentFCV(conn);
    const suite = getSuiteFCVInputs(conn);
    const expectedFCV = computeExpectedSuiteFCV(suite, getSuiteFCVs());
    assert.eq(currentFCV, expectedFCV, "The fixture FCV does not match the suite expectation", {
        currentFCV,
        expectedFCV,
        host: conn.host,
        ...suite,
    });
    return true;
}

/**
 * Returns true if we are running in a test suite with stable FCV.
 */
export function isStableFCVSuite() {
    return !TestData.isRunningFCVUpgradeDowngradeSuite;
}

export function isFCVgt(conn, targetVersion) {
    const lowestFCV = isStableFCVSuite() ? getCurrentFCV(conn) : lastLTSFCV;
    return MongoRunner.compareBinVersions(lowestFCV, targetVersion) > 0;
}

export function isFCVgte(conn, targetVersion) {
    const lowestFCV = isStableFCVSuite() ? getCurrentFCV(conn) : lastLTSFCV;
    return MongoRunner.compareBinVersions(lowestFCV, targetVersion) >= 0;
}

export function isFCVlt(conn, targetVersion) {
    const highestFCV = isStableFCVSuite() ? getCurrentFCV(conn) : latestFCV;
    return MongoRunner.compareBinVersions(highestFCV, targetVersion) < 0;
}

export function isFCVlte(conn, targetVersion) {
    const highestFCV = isStableFCVSuite() ? getCurrentFCV(conn) : latestFCV;
    return MongoRunner.compareBinVersions(highestFCV, targetVersion) <= 0;
}

export function isFCVeq(conn, targetVersion) {
    assert(
        isStableFCVSuite(),
        "Can't use `isFCVeq` function in suites that perform backround FCV transitions.",
    );
    const currentFCV = getCurrentFCV(conn);
    return MongoRunner.compareBinVersions(currentFCV, targetVersion) == 0;
}
