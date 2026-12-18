/**
 * Test that the query stats server parameters can be set via their new canonical names as well as
 * via their old, deprecated 'internalQueryStats*' names, and that using a deprecated name logs a
 * deprecation warning (id 636300) naming both the deprecated and the canonical parameter.
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";

const kParams = [
    {
        newName: "queryStatsSampleRate",
        oldName: "internalQueryStatsSampleRate",
        startupValue: 0.5,
        values: [0.6, 0.7],
    },
    {
        newName: "queryStatsWriteCmdSampleRate",
        oldName: "internalQueryStatsWriteCmdSampleRate",
        startupValue: 0.25,
        values: [0.35, 0.45],
    },
];

describe("Query stats deprecated parameter names", function () {
    let mongod;

    before(function () {
        mongod = MongoRunner.runMongod({
            setParameter: Object.fromEntries(kParams.map((p) => [p.oldName, p.startupValue])),
        });
    });

    after(function () {
        if (mongod) {
            MongoRunner.stopMongod(mongod);
        }
    });

    it("exposes the startup value under both the canonical and deprecated names", function () {
        const admin = mongod.getDB("admin");
        for (const {newName, oldName, startupValue} of kParams) {
            for (const name of [newName, oldName]) {
                const res = assert.commandWorked(admin.runCommand({getParameter: 1, [name]: 1}));
                assert.eq(startupValue, res[name], "unexpected startup value", {param: name, res});
            }
        }
    });

    it("keeps the canonical and deprecated names reading the same value", function () {
        const admin = mongod.getDB("admin");
        for (const {newName, oldName, values} of kParams) {
            // Set via the new name; the old name must read the same value.
            assert.commandWorked(admin.runCommand({setParameter: 1, [newName]: values[0]}));
            let res = assert.commandWorked(admin.runCommand({getParameter: 1, [oldName]: 1}));
            assert.eq(values[0], res[oldName], "value not visible via deprecated name", {
                param: oldName,
                res,
            });

            // Set via the deprecated name; the new name must read the same value.
            assert.commandWorked(admin.runCommand({setParameter: 1, [oldName]: values[1]}));
            res = assert.commandWorked(admin.runCommand({getParameter: 1, [newName]: 1}));
            assert.eq(values[1], res[newName], "value not visible via canonical name", {
                param: newName,
                res,
            });
        }
    });

    it("logs a deprecation warning naming both names for each deprecated startup usage", function () {
        for (const {newName, oldName} of kParams) {
            checkLog.containsJson(mongod, 636300, {
                deprecatedName: oldName,
                canonicalName: newName,
                action: "setAtStartup",
            });
        }
    });

    it("logs a deprecation warning when the window-based rate limiter is used", function () {
        const admin = mongod.getDB("admin");
        assert.commandWorked(admin.runCommand({setParameter: 1, internalQueryStatsRateLimit: -1}));
        checkLog.containsJson(mongod, 9260800, {parameter: "internalQueryStatsRateLimit"});
    });
});
