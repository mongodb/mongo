/**
 * Confirms that unique index builds fail after a primary steps down during the collection
 * scan phase. The new primary will discover a duplicate key violation and abort the build.
 * @tags: [
 *   requires_replication,
 * ]
 */
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {IndexBuildTest} from "jstests/noPassthrough/libs/index_builds/index_build.js";

const rst = new ReplSetTest({
    nodes: [{}, {}],
});
const nodes = rst.startSet();
rst.initiate(null, null, {initiateWithDefaultElectionTimeout: true});

const primary = rst.getPrimary();
const dbName = "test";
const collName = "coll";
const testDB = primary.getDB(dbName);
const coll = testDB.getCollection(collName);

assert.commandWorked(coll.insert({a: 1}));

IndexBuildTest.pauseIndexBuilds(primary);
IndexBuildTest.pauseIndexBuilds(rst.getSecondary());

const createIdx = IndexBuildTest.startIndexBuild(
    primary,
    coll.getFullName(),
    {a: 1},
    {unique: true},
);

function waitForIndexBuildToScanCollection(node) {
    const db = node.getDB(dbName);
    const opId = IndexBuildTest.waitForIndexBuildToScanCollection(db, collName, "a_1");
    IndexBuildTest.assertIndexBuildCurrentOpContents(db, opId);
}

waitForIndexBuildToScanCollection(primary);

// Step down the primary.
assert.commandWorked(primary.adminCommand({replSetStepDown: 60, force: true}));

// Confirm failover.
const newPrimary = rst.getPrimary();
assert.neq(primary.port, newPrimary.port);

// Insert a duplicate, which should succeed. This will cause the index build to fail later on.
assert.commandWorked(newPrimary.getDB(dbName).getCollection(collName).insert({a: 1}));

// Wait for the index build to resume on the new primary.
waitForIndexBuildToScanCollection(newPrimary);

// Wait for the index build to stop.
IndexBuildTest.resumeIndexBuilds(primary);
IndexBuildTest.resumeIndexBuilds(newPrimary);
IndexBuildTest.waitForIndexBuildToStop(testDB);
IndexBuildTest.waitForIndexBuildToStop(newPrimary.getDB(dbName));

const exitCode = createIdx({checkExitSuccess: false});
assert.neq(0, exitCode, "expected shell to exit abnormally due to index build being interrupted");

// The index build should have failed because of the duplicate key violation.
rst.awaitReplication();
const primaryColl = rst.getPrimary().getDB(dbName).getCollection(collName);
let res = assert.commandWorked(primaryColl.validate());
assert(res.valid, "expected validation to succeed: " + tojson(res));

const secondaryColl = rst.getSecondary().getDB(dbName).getCollection(collName);
res = assert.commandWorked(secondaryColl.validate());
assert(res.valid, "expected validation to succeed: " + tojson(res));

IndexBuildTest.assertIndexes(primaryColl, 1, ["_id_"]);
IndexBuildTest.assertIndexes(secondaryColl, 1, ["_id_"]);

rst.stopSet();
