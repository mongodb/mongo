/**
 * Unit-tests the suite FCV expectation for selected binary pairs using synthetic versions;
 * starts no servers.
 */
import {computeExpectedSuiteFCV} from "jstests/libs/feature_compatibility_version.js";
import {describe, it} from "jstests/libs/mochalite.js";

const preBump = {latest: "42.3", lastContinuous: "42.2", lastLTS: "42.2", lastStable: "42.2"};
const postBump = {latest: "42.4", lastContinuous: "42.3", lastLTS: "42.2", lastStable: "42.3"};
const nextBump = {latest: "42.5", lastContinuous: "42.4", lastLTS: "42.2", lastStable: "42.4"};

function dscLastPatch(selectedLastPatchFCV, runAllFeatureFlagTests) {
    return {
        multiversionBinVersion: "last-patch",
        mixedBinVersions: "old_new",
        isDisaggregatedStorage: true,
        runAllFeatureFlagTests,
        selectedLastPatchFCV,
    };
}

describe("DSC last-patch suite FCV follows the selected binary pair", function () {
    // The target advances with the selection fixed, then the selection catches up; plus a
    // last-LTS selection after the bump.
    const pairs = [
        {fcvs: preBump, selected: "42.3", noFF: "42.2", allFF: "42.3"},
        {fcvs: postBump, selected: "42.3", noFF: "42.3", allFF: "42.3"},
        {fcvs: postBump, selected: "42.4", noFF: "42.3", allFF: "42.4"},
        {fcvs: postBump, selected: "42.2", noFF: "42.2", allFF: "42.2"},
    ];
    for (const {fcvs, selected, noFF, allFF} of pairs) {
        for (const allFlags of [false, true]) {
            it(`latest=${fcvs.latest}, selected=${selected}, allFF=${allFlags}`, function () {
                assert.eq(
                    allFlags ? allFF : noFF,
                    computeExpectedSuiteFCV(dscLastPatch(selected, allFlags), fcvs),
                );
            });
        }
    }

    it("rejects a selected FCV the build under test does not support", function () {
        for (const allFlags of [false, true]) {
            const error = assert.throws(() =>
                computeExpectedSuiteFCV(dscLastPatch("42.3", allFlags), nextBump),
            );
            assert.includes(error.message, "Selected last-patch FCV is not supported");
        }
    });

    it("rejects a missing or failed selection and reports it", function () {
        for (const lastPatchBinary of [undefined, null, {error: "Invalid last-patch metadata"}]) {
            const suite = {
                ...dscLastPatch(lastPatchBinary?.fcv, true),
                lastPatchBinary,
            };
            const error = assert.throws(() => computeExpectedSuiteFCV(suite, postBump));
            assert.includes(error.message, "Selected last-patch FCV is not supported");
            assert.docEq(lastPatchBinary, error.extraAttr.suite.lastPatchBinary);
        }
    });
});

describe("other suites keep their expectations", function () {
    it("ASC last-patch expects latest regardless of the selection", function () {
        for (const allFlags of [false, true]) {
            const suite = {...dscLastPatch("42.3", allFlags), isDisaggregatedStorage: false};
            assert.eq(postBump.latest, computeExpectedSuiteFCV(suite, postBump));
        }
    });

    it("single-version suites expect latest, or last-stable on DSC without feature flags", function () {
        for (const isDisaggregatedStorage of [false, true]) {
            for (const runAllFeatureFlagTests of [false, true]) {
                assert.eq(
                    isDisaggregatedStorage && !runAllFeatureFlagTests
                        ? postBump.lastStable
                        : postBump.latest,
                    computeExpectedSuiteFCV(
                        {isDisaggregatedStorage, runAllFeatureFlagTests},
                        postBump,
                    ),
                );
            }
        }
    });

    it("last-lts and last-continuous suites expect their pinned FCV", function () {
        for (const [multiversionBinVersion, expected] of [
            ["last-lts", postBump.lastLTS],
            ["last-continuous", postBump.lastContinuous],
        ]) {
            const suite = {multiversionBinVersion, mixedBinVersions: "new_old"};
            assert.eq(expected, computeExpectedSuiteFCV(suite, postBump));
        }
    });

    it("mixed binaries without a recognized multiversion mode are rejected", function () {
        const error = assert.throws(() =>
            computeExpectedSuiteFCV({mixedBinVersions: "old_new"}, postBump),
        );
        assert.includes(error.message, "Cannot determine expected FCV for a multiversion suite");
    });
});
