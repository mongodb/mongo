/**
 * Tests the behavior of the commands registered by the mock_commands extension.
 *
 * @tags: [featureFlagExtensionsAPI, featureFlagExtensionCommands, requires_fcv_91]
 */
import {describe, it} from "jstests/libs/mochalite.js";

describe("extension commands", function () {
    it("testEcho echoes the request and namespace", function () {
        const testDb = db.getSiblingDB(jsTestName());

        let res = assert.commandWorked(testDb.runCommand({testEcho: "coll", message: "hello"}));
        assert.eq(res.request.message, "hello", {res});
        assert.eq(res.db, testDb.getName(), {res});
        assert.eq(res.coll, "coll", {res});

        // A command that does not name a collection passes an empty collection name.
        res = assert.commandWorked(testDb.runCommand({testEcho: 1}));
        assert.eq(res.db, testDb.getName(), {res});
        assert.eq(res.coll, "", {res});
    });
});
