/**
 * Tests that the drop pending ident reaper retries table drops when ObjectIsBusy is returned.
 *
 * @tags: [
 *     requires_persistence,
 *     requires_replication,
 *     requires_wiredtiger
 * ]
 */
import {getUriForColl, getUriForIndex} from "jstests/disk/libs/wt_file_helper.js";
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

const rst = new ReplSetTest({
    nodes: 1,
    nodeOptions: {
        setParameter: {
            logComponentVerbosity: tojson({storage: 1}),
        },
    },
});
rst.startSet();
rst.initiate();

const primary = rst.getPrimary();

const dbName = "test";
const db = primary.getDB(dbName);

// Pause background checkpoints so the test controls when the checkpoint timestamp advances.
const pauseCheckpoint = configureFailPoint(primary, "pauseCheckpointThread");
// Keep oldest at stable without relying on different history window settings in ASC and DSC.
const advanceOldest = configureFailPoint(primary, "WTSetOldestTSToStableTS");
// Inject EBUSY at the WiredTiger table drop, after the reaper selects an eligible ident.
const dropBusy = configureFailPoint(primary, "WTDropEBUSY");

assert.commandWorked(db.createCollection("toDrop"));
assert.commandWorked(db.createCollection("toWrite"));

const collUri = getUriForColl(db.getCollection("toDrop"));
const indexUri = getUriForIndex(db.getCollection("toDrop"), /*indexName=*/ "_id_");

assert(db.getCollection("toDrop").drop());

function advanceCheckpoint() {
    // The reaper needs the oldest and checkpoint timestamps to be newer than the drop.
    const {operationTime} = assert.commandWorked(
        db.runCommand({insert: "toWrite", documents: [{x: 1}], writeConcern: {w: "majority"}}),
    );
    rst.waitForStableTimestampTobeAdvanced(primary, operationTime);
    // Take the checkpoint only after the post-drop write is visible at the stable timestamp.
    assert.commandWorked(primary.adminCommand({fsync: 1}));
}

// Check each ident: two busy messages for the same ident would not prove both drops were attempted.
advanceCheckpoint();
for (const ident of [collUri, indexUri]) {
    checkLog.containsJson(primary, 6936300, {ident});
}

// Advance the checkpoint again so the reaper retries both drops without the injected error.
dropBusy.off();
advanceCheckpoint();
for (const ident of [collUri, indexUri]) {
    checkLog.containsJson(primary, 6776600, {ident});
}

advanceOldest.off();
pauseCheckpoint.off();

rst.stopSet();
