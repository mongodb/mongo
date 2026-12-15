/**
 * Tests the internal `_generateSortedIndexKeyRanges` command.
 *
 * @tags: [
 *   requires_replication,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

describe("_generateSortedIndexKeyRanges command", function () {
    before(function () {
        this.rst = new ReplSetTest({
            nodes: 2,
            auth: "",
            keyFile: "jstests/libs/key1",
        });
        this.rst.startSet();
        this.rst.initiate();

        this.primary = this.rst.getPrimary();
        assert(this.primary.getDB("local").auth("__system", "foopdedoop"));
        this.primaryDB = this.primary.getDB(jsTestName());
        assert.commandWorked(this.primaryDB.createCollection("stub"));
        this.collUUID = this.primaryDB.getCollection("stub").getUUID();
    });

    after(function () {
        if (this.rst) {
            this.rst.stopSet();
        }
    });

    const makeRequest = (collUUID) => ({
        _generateSortedIndexKeyRanges: collUUID,
        indexes: ["x_1"],
        start: 0,
        end: 10,
        readConcern: {level: "majority"},
    });

    it("accepts the request and returns an empty cursor", function () {
        const res = assert.commandWorked(this.primaryDB.runCommand(makeRequest(this.collUUID)));

        assert.eq(1, res.ok, "command failed", {res});
        assert.eq(0, res.cursor.id, "cursor should be exhausted", {res});
        assert.eq(this.primaryDB.getName(), res.cursor.ns, "wrong namespace", {res});
        assert.eq([], res.cursor.firstBatch, "stub should return no keys", {res});
    });

    it("rejects a collection name instead of a UUID", function () {
        assert.commandFailed(this.primaryDB.runCommand(makeRequest("stub")));
    });

    it("rejects a request missing required fields", function () {
        const request = makeRequest(this.collUUID);
        delete request.indexes;

        assert.commandFailedWithCode(
            this.primaryDB.runCommand(request),
            ErrorCodes.IDLFailedToParse,
        );
    });

    it("requires internal authorization", function () {
        const unauthenticatedPrimary = new Mongo(this.primary.host);

        assert.commandFailedWithCode(
            unauthenticatedPrimary.getDB(jsTestName()).runCommand(makeRequest(this.collUUID)),
            ErrorCodes.Unauthorized,
        );
    });

    it("runs on secondaries", function () {
        const secondary = new Mongo(this.rst.getSecondary().host);
        assert(secondary.getDB("local").auth("__system", "foopdedoop"));
        secondary.setSecondaryOk();
        const secondaryDB = secondary.getDB(jsTestName());

        const res = assert.commandWorked(secondaryDB.runCommand(makeRequest(this.collUUID)));

        assert.eq(0, res.cursor.id, "cursor should be exhausted", {res});
        assert.eq([], res.cursor.firstBatch, "stub should return no keys", {res});
    });
});
