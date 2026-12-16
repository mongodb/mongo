/**
 * Tests the server parameter internalQueryClassicPlanEvaluationMaxMemoryBytes: startup and
 * runtime setParameter, getParameter roundtrip, and validator bounds.
 *
 * @tags: [
 *   requires_fcv_90,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {runWithKnobs} from "jstests/libs/query/knob_utils.js";

const kParam = "internalQueryClassicPlanEvaluationMaxMemoryBytes";

describe("internalQueryClassicPlanEvaluationMaxMemoryBytes server parameter", function () {
    let conn;
    let adminDB;

    function getParam() {
        const res = assert.commandWorked(adminDB.adminCommand({getParameter: 1, [kParam]: 1}));
        assert(res.hasOwnProperty(kParam), "getParameter did not return parameter", {res, kParam});
        return res[kParam];
    }

    before(function () {
        conn = MongoRunner.runMongod({setParameter: {[kParam]: 123456}});
        assert.neq(null, conn, "mongod was unable to start with parameter", {kParam});
        adminDB = conn.getDB("admin");
    });

    after(function () {
        if (conn) {
            MongoRunner.stopMongod(conn);
        }
    });

    it("supports startup and runtime setParameter/getParameter roundtrip", function () {
        // Startup value.
        assert.eq(getParam(), 123456);

        // Runtime setParameter and getParameter roundtrip, including 0 (disables the cap).
        assert.commandWorked(adminDB.adminCommand({setParameter: 1, [kParam]: 0}));
        assert.eq(getParam(), 0);

        // runWithKnobs sets the value and restores the previous one afterwards.
        runWithKnobs(
            adminDB,
            () => {
                assert.eq(getParam(), 4096);
            },
            {[kParam]: 4096},
        );
        assert.eq(getParam(), 0, "runWithKnobs must restore the previous value");
    });

    it("rejects values below the validator minimum without changing the value", function () {
        assert.commandFailedWithCode(
            adminDB.adminCommand({setParameter: 1, [kParam]: -1}),
            ErrorCodes.BadValue,
        );
        assert.eq(getParam(), 0);
    });
});
