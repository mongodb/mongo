/**
 * Verifies startup of the last-patch binary selected and provisioned for this run.
 * @tags: [requires_multiversion]
 */
import {describe, it} from "jstests/libs/mochalite.js";

describe("last-patch process startup", function () {
    it("starts the selected old binary and the latest binary", function () {
        const selection = MongoRunner.getLastPatchBinary();
        const old = MongoRunner.runMongod({binVersion: "last-patch"});
        assert.neq(null, old);
        try {
            assert(MongoRunner.areBinVersionsTheSame(selection.fcv, old.fullOptions.binVersion));
            assert.eq(selection.binSuffix, old.fullOptions.binSuffix);
            const oldBuild = assert.commandWorked(old.adminCommand({buildInfo: 1}));
            assert(oldBuild.version.startsWith(`${selection.fcv}.`), "Unexpected selected series", {
                selection,
                oldBuild,
            });
            const current = MongoRunner.runMongod({binVersion: "latest"});
            assert.neq(null, current);
            try {
                const currentBuild = assert.commandWorked(current.adminCommand({buildInfo: 1}));
                assert.eq(version(), currentBuild.version);
                assert.neq(oldBuild.gitVersion, currentBuild.gitVersion);
            } finally {
                MongoRunner.stopMongod(current);
            }
        } finally {
            MongoRunner.stopMongod(old);
        }
    });
});
