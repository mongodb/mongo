/**
 * Tests that a user with access only to a view whose definition $unionWith's a filtering view
 * cannot read the documents and fields the filtering view hides by $lookup'ing into the outer view.
 *
 * @tags: [requires_auth]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";

// Multiple users cannot be authenticated on one connection within a session.
TestData.disableImplicitSessions = true;

const kDbName = jsTestName();
const kVisibleIds = ["base1", "pub1"];

function sortedIds(docs) {
    return docs.map((d) => d._id).sort();
}

describe("$lookup into a view that $unionWith's a filtering view", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({auth: ""});
        this.adminDB = this.conn.getDB("admin");
        assert.commandWorked(
            this.adminDB.runCommand({createUser: "admin", pwd: "admin", roles: ["root"]}),
        );
        assert(this.adminDB.auth("admin", "admin"));

        this.testDB = this.conn.getDB(kDbName);
        const testDB = this.testDB;
        assert.commandWorked(testDB.base.insert({_id: "base1", k: 1, public: true}));
        assert.commandWorked(
            testDB.secret.insert([
                {_id: "pub1", k: 1, public: true, ssn: "987-65-4321"},
                {_id: "SECRET1", k: 1, public: false, ssn: "123-45-6789"},
            ]),
        );
        // innerView hides SECRET1 and every ssn field; outerView unions it onto base.
        assert.commandWorked(
            testDB.createView("innerView", "secret", [
                {$match: {public: true}},
                {$project: {ssn: 0}},
            ]),
        );
        assert.commandWorked(
            testDB.createView("outerView", "base", [
                {$unionWith: {coll: "innerView", pipeline: []}},
            ]),
        );

        assert.commandWorked(
            testDB.runCommand({
                createRole: "outerViewReader",
                privileges: [{resource: {db: kDbName, collection: "outerView"}, actions: ["find"]}],
                roles: [],
            }),
        );
        assert.commandWorked(
            testDB.runCommand({createUser: "viewUser", pwd: "pwd", roles: ["outerViewReader"]}),
        );
        this.adminDB.logout();
        assert(testDB.auth("viewUser", "pwd"));
    });

    after(function () {
        this.testDB.logout();
        assert(this.adminDB.auth("admin", "admin"));
        assert.commandWorked(this.testDB.dropDatabase());
        MongoRunner.stopMongod(this.conn);
    });

    it("denies direct reads of the backing collection", function () {
        assert.commandFailedWithCode(
            this.testDB.runCommand({find: "secret"}),
            ErrorCodes.Unauthorized,
        );
    });

    it("returns only the visible documents on a direct read of outerView", function () {
        assert.eq(sortedIds(this.testDB.outerView.find().toArray()), kVisibleIds);
    });

    it("returns only the visible documents through a self-$lookup on outerView", function () {
        const result = this.testDB.outerView
            .aggregate([{$limit: 1}, {$lookup: {from: "outerView", pipeline: [], as: "r"}}])
            .toArray();
        assert.eq(result.length, 1, "expected one outer doc", {result});
        assert.eq(sortedIds(result[0].r), kVisibleIds, "unexpected joined ids", {result});
        for (const doc of result[0].r) {
            assert(!doc.hasOwnProperty("ssn"), "ssn leaked through $lookup", {doc});
        }
    });
});
