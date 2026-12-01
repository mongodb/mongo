/**
 * Tests that the 'appendOplogNote' command on mongos correctly performs a no-op write on each
 * shard and advances the $clusterTime.
 */

import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

const st = new ShardingTest({
    mongos: 1,
    shards: 2,
    rs: {nodes: 2},
});
const admin = st.getDB("admin");
const shardOnePrimary = st.rs0.getPrimary();
const shardTwoPrimary = st.rs1.getPrimary();

// Test that issuing the command without the 'data' field results in an error.
let res = assert.commandFailed(admin.runCommand({appendOplogNote: 1}));
assert.eq(res.code, ErrorCodes.NoSuchKey);
assert(res.hasOwnProperty("raw"), res);

// Test that the error response contains the correct fields.
const appendOplogNoteFailpoint = configureFailPoint(shardOnePrimary, "failCommand", {
    errorCode: ErrorCodes.HostUnreachable,
    failCommands: ["appendOplogNote"],
    failInternalCommands: true,
});

res = assert.commandFailed(admin.runCommand({appendOplogNote: 1, data: {a: 1}}));
assert(res.hasOwnProperty("errmsg"), res);
assert.eq(res.code, ErrorCodes.HostUnreachable);
assert(res.hasOwnProperty("raw"), res);

appendOplogNoteFailpoint.wait();
appendOplogNoteFailpoint.off();

// Test that a successful 'appendOplogNote' command performs a no-op write and advances the
// $clusterTime.
const shardOneBefore = assert.commandWorked(
    shardOnePrimary.getDB("admin").runCommand({replSetGetStatus: 1}),
);
const shardTwoBefore = assert.commandWorked(
    shardTwoPrimary.getDB("admin").runCommand({replSetGetStatus: 1}),
);

res = assert.commandWorked(admin.runCommand({appendOplogNote: 1, data: {a: 2}}));
assert(res.hasOwnProperty("raw"), res);

const shardOneAfter = assert.commandWorked(
    shardOnePrimary.getDB("admin").runCommand({replSetGetStatus: 1}),
);
const shardTwoAfter = assert.commandWorked(
    shardTwoPrimary.getDB("admin").runCommand({replSetGetStatus: 1}),
);

assert.lt(shardOneBefore.members[0].optime.ts, shardOneAfter.members[0].optime.ts);
assert.lt(shardTwoBefore.members[0].optime.ts, shardTwoAfter.members[0].optime.ts);

// Test that the note is present in the shard oplogs, and its timestamp is between the optimes
// before and after the 'appendOplogNote' no-op write.
const noteShardOne = shardOnePrimary.getDB("local").oplog.rs.findOne({
    op: "n",
    o: {a: 2},
    ts: {$gt: shardOneBefore.members[0].optime.ts, $lte: shardOneAfter.members[0].optime.ts},
});
const noteShardTwo = shardTwoPrimary.getDB("local").oplog.rs.findOne({
    op: "n",
    o: {a: 2},
    ts: {$gt: shardTwoBefore.members[0].optime.ts, $lte: shardTwoAfter.members[0].optime.ts},
});

assert.neq(noteShardOne, null, `Missing oplog note on ${shardOnePrimary.host}`);
assert.neq(noteShardTwo, null, `Missing oplog note on ${shardTwoPrimary.host}`);

st.stop();
