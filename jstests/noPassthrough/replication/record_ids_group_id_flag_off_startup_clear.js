/*
 * Tests that a node starting with the recordIdsReplicated feature flag off drops a persisted
 * 'local.replset.recordIdsGroupId' marker before joining replication, and that the flag is
 * startup-only: a runtime setParameter flip on a live primary would stop rid emission before
 * secondaries stop trusting rids, so it must be rejected.
 *
 * @tags: [
 *   requires_replication,
 *   # The test restarts the node and asserts on state persisted across the restart.
 *   requires_persistence,
 * ]
 */
import {ReplSetTest} from "jstests/libs/replsettest.js";

const markerCollName = "replset.recordIdsGroupId";

const rst = new ReplSetTest({
    name: jsTestName(),
    nodes: 1,
    nodeOptions: {setParameter: {featureFlagRecordIdsReplicated: true}},
});
rst.startSet();
rst.initiate();

let primary = rst.getPrimary();

// The flag is registered startup-only: it cannot be toggled on a live node.
assert.commandFailedWithCode(
    primary.adminCommand({setParameter: 1, featureFlagRecordIdsReplicated: false}),
    ErrorCodes.IllegalOperation,
);
const paramDetails = assert.commandWorked(
    primary.adminCommand({getParameter: {showDetails: true}, featureFlagRecordIdsReplicated: 1}),
);
assert.eq(paramDetails.featureFlagRecordIdsReplicated.settableAtRuntime, false);
assert.eq(paramDetails.featureFlagRecordIdsReplicated.settableAtStartup, true);

const markerCollExists = (node) =>
    node.getDB("local").getCollectionInfos({name: markerCollName}).length > 0;

// Startup with the flag on creates the marker collection, and the step-up no-op mints a groupId
// into it.
assert(markerCollExists(primary), "flag-on startup must create the recordIdsGroupId collection");
let markerColl = primary.getDB("local").getCollection(markerCollName);
const mintedDocs = markerColl.find().toArray();
assert.eq(mintedDocs.length, 1, "step-up must mint a recordIdsGroupId", {mintedDocs});
const originalGroupId = mintedDocs[0].groupId;

// A flag-off restart drops the marker collection before joining replication.
rst.restart(rst.getNodeId(primary), {setParameter: {featureFlagRecordIdsReplicated: false}});
primary = rst.getPrimary();
assert(!markerCollExists(primary), "flag-off startup must drop the recordIdsGroupId collection");

// The flag-off node still rejects a runtime flip back on.
assert.commandFailedWithCode(
    primary.adminCommand({setParameter: 1, featureFlagRecordIdsReplicated: true}),
    ErrorCodes.IllegalOperation,
);

// A flag-on restart recreates the collection. The dropped membership does not resurface: the
// node is groupless, so its step-up mints a fresh groupId.
rst.restart(rst.getNodeId(primary), {setParameter: {featureFlagRecordIdsReplicated: true}});
primary = rst.getPrimary();
assert(markerCollExists(primary), "flag-on startup must recreate the recordIdsGroupId collection");
markerColl = primary.getDB("local").getCollection(markerCollName);
const remintedDocs = markerColl.find().toArray();
assert.eq(remintedDocs.length, 1, "step-up must mint a fresh recordIdsGroupId", {remintedDocs});
assert.neq(
    remintedDocs[0].groupId,
    originalGroupId,
    "the dropped groupId must not resurface after a flag-off restart",
    {originalGroupId, remintedDocs},
);

rst.stopSet();
