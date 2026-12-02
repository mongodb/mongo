/**
 * Tests that modal validation ('--validate') reports a failed engine-wide verification: the
 * failure is logged with its status, the sweep summary reports issues, and per-collection
 * validation still runs.
 *
 * @tags: [
 *   requires_persistence,
 *   requires_wiredtiger,
 * ]
 */

import {checkLog} from "src/mongo/shell/check_log.js";
import {it, before, describe} from "jstests/libs/mochalite.js";

const dbpath = MongoRunner.dataPath + "modal_validate_engine_verify";
const successLog = MongoRunner.dataPath + "modal_validate_engine_verify_success.log";
const failureLog = MongoRunner.dataPath + "modal_validate_engine_verify_failure.log";

describe("Modal Validate reports engine-wide verification failure", () => {
    before(() => {
        const conn = MongoRunner.runMongod({dbpath: dbpath});
        const testDB = conn.getDB("test");
        assert.commandWorked(testDB.createCollection("coll"));
        assert.commandWorked(testDB["coll"].insert({a: 1}));
        MongoRunner.stopMongod(conn);
    });

    it("Engine-wide verification succeeds", () => {
        MongoRunner.runMongod({
            dbpath: dbpath,
            validate: "",
            noCleanData: true,
            logpath: successLog,
        });
        assert(
            !checkLog.checkContainsOnceJson(successLog, 13618302),
            "Unexpected engine verification failure log",
        );
        assert(
            checkLog.checkContainsOnceJson(successLog, 9437303),
            "Expected 'detected no issues' summary log",
        );
    });

    it("Engine-wide verification failure is logged and reflected in the summary", () => {
        MongoRunner.runMongod({
            dbpath: dbpath,
            validate: "",
            noCleanData: true,
            logpath: failureLog,
            setParameter: {"failpoint.wiredTigerVerifyError": tojson({mode: "alwaysOn"})},
        });
        assert(
            checkLog.checkContainsOnceJson(failureLog, 13618302),
            "Expected engine verification failure log",
        );
        assert(
            checkLog.checkContainsOnceJson(failureLog, 9437304),
            "Expected 'found issues' summary log",
        );
        assert(
            !checkLog.checkContainsOnceJson(failureLog, 9437303),
            "Unexpected 'detected no issues' summary log",
        );
        // The sweep still validates the collections.
        assert(
            checkLog.checkContainsOnceJson(failureLog, 9437301, {
                results: (r) => r && r.ns === "test.coll" && r.valid === true,
            }),
            "Expected per-collection validation to still run and validate test.coll",
        );
    });
});
