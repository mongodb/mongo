// Tests that a change stream returns the stream of results continuously, without any gaps or
// 'retryNeeded' entries, while chunks are being migrated to a new shard.
// @tags: [
//   requires_majority_read_concern,
//   uses_change_streams,
// ]
// TODO WT-3864: Re-enable test for LSM once transaction visibility bug in LSM is resolved.
import {ChangeStreamTest} from "jstests/libs/query/change_stream_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

if (jsTest.options().wiredTigerCollectionConfigString === "type=lsm") {
    jsTestLog("Skipping test because we're running with WiredTiger's LSM tree.");
    quit();
}

const rsNodeOptions = {
    // Use a higher frequency for periodic noops to speed up the test.
    setParameter: {periodicNoopIntervalSecs: 1, writePeriodicNoops: true},
};
const st = new ShardingTest({
    shards: 2,
    mongos: 1,
    rs: {nodes: 1},
    other: {rsOptions: rsNodeOptions},
});

const mongos = st.s;
const mongosColl = mongos.getCollection("test.foo");
const mongosDB = mongos.getDB("test");

// Enable sharding to inform mongos of the database, allowing us to open a cursor.
// Make sure all chunks start on shard 0.
assert.commandWorked(
    mongos.adminCommand({enableSharding: mongosDB.getName(), primaryShard: st.shard0.shardName}),
);

const cst = new ChangeStreamTest(mongosDB);
const ns = {db: mongosDB.getName(), coll: mongosColl.getName()};
const insertEvent = (id) => ({
    operationType: "insert",
    ns,
    documentKey: {_id: id},
    fullDocument: {_id: id},
});

// Open a change stream cursor before the collection is sharded.
const changeStream = cst.startWatchingChanges({
    pipeline: [{$changeStream: {}}],
    collection: mongosColl,
});
cst.assertNoChange(changeStream);

jsTestLog("Sharding collection");
// Once we have a cursor, actually shard the collection.
assert.commandWorked(
    mongos.adminCommand({shardCollection: mongosColl.getFullName(), key: {_id: 1}}),
);

// Insert two documents.
assert.commandWorked(mongosColl.insert({_id: 0}, {writeConcern: {w: "majority"}}));
assert.commandWorked(mongosColl.insert({_id: 20}, {writeConcern: {w: "majority"}}));

// Split the collection into two chunks: [MinKey, 10) and [10, MaxKey].
assert.commandWorked(mongos.adminCommand({split: mongosColl.getFullName(), middle: {_id: 10}}));

jsTestLog("Migrating [10, MaxKey] chunk to shard1.");
assert.commandWorked(
    mongos.adminCommand({
        moveChunk: mongosColl.getFullName(),
        find: {_id: 20},
        to: st.shard1.shardName,
        _waitForDelete: true,
    }),
);

cst.assertNextChangesEqualUnordered({
    cursor: changeStream,
    expectedChanges: [insertEvent(0), insertEvent(20)],
});

// Insert into both the chunks.
assert.commandWorked(mongosColl.insert({_id: 1}, {writeConcern: {w: "majority"}}));
assert.commandWorked(mongosColl.insert({_id: 21}, {writeConcern: {w: "majority"}}));

// Split again, and move a second chunk to the first shard. The new chunks are:
// [MinKey, 0), [0, 10), and [10, MaxKey].
jsTestLog("Moving [MinKey, 0] to shard 1");
assert.commandWorked(mongos.adminCommand({split: mongosColl.getFullName(), middle: {_id: 0}}));
assert.commandWorked(
    mongos.adminCommand({
        moveChunk: mongosColl.getFullName(),
        find: {_id: 5},
        to: st.shard1.shardName,
        _waitForDelete: true,
    }),
);

// Insert again, into all three chunks.
assert.commandWorked(mongosColl.insert({_id: -2}, {writeConcern: {w: "majority"}}));
assert.commandWorked(mongosColl.insert({_id: 2}, {writeConcern: {w: "majority"}}));
assert.commandWorked(mongosColl.insert({_id: 22}, {writeConcern: {w: "majority"}}));

// Make sure we can see all the inserts, without any 'retryNeeded' entries.
cst.assertNextChangesEqualUnordered({
    cursor: changeStream,
    expectedChanges: [
        insertEvent(1),
        insertEvent(21),
        insertEvent(-2),
        insertEvent(2),
        insertEvent(22),
    ],
});

// Make sure we're at the end of the stream.
cst.assertNoChange(changeStream);

// Test that migrating the last chunk to shard 1 (meaning all chunks are now on the same shard)
// will not invalidate the change stream.

// Insert into all three chunks.
jsTestLog("Insert into all three chunks");
assert.commandWorked(mongosColl.insert({_id: -3}, {writeConcern: {w: "majority"}}));
assert.commandWorked(mongosColl.insert({_id: 3}, {writeConcern: {w: "majority"}}));
assert.commandWorked(mongosColl.insert({_id: 23}, {writeConcern: {w: "majority"}}));

jsTestLog("Move the [Minkey, 0) chunk to shard 1.");
assert.commandWorked(
    mongos.adminCommand({
        moveChunk: mongosColl.getFullName(),
        find: {_id: -5},
        to: st.shard1.shardName,
        _waitForDelete: true,
    }),
);

// Insert again, into all three chunks.
assert.commandWorked(mongosColl.insert({_id: -4}, {writeConcern: {w: "majority"}}));
assert.commandWorked(mongosColl.insert({_id: 4}, {writeConcern: {w: "majority"}}));
assert.commandWorked(mongosColl.insert({_id: 24}, {writeConcern: {w: "majority"}}));

// Make sure we can see all the inserts, without any 'retryNeeded' entries.
cst.assertNextChangesEqualUnordered({
    cursor: changeStream,
    expectedChanges: [
        insertEvent(-3),
        insertEvent(3),
        insertEvent(23),
        insertEvent(-4),
        insertEvent(4),
        insertEvent(24),
    ],
});

// Now test that adding a new shard and migrating a chunk to it will continue to
// return the correct results.
const newShard = new ReplSetTest({name: "newShard", nodes: 1, nodeOptions: rsNodeOptions});
newShard.startSet({shardsvr: ""});
newShard.initiate();
assert.commandWorked(mongos.adminCommand({addShard: newShard.getURL(), name: "newShard"}));

// At this point, there haven't been any migrations to that shard; check that the changeStream
// works normally.
assert.commandWorked(mongosColl.insert({_id: -5}, {writeConcern: {w: "majority"}}));
assert.commandWorked(mongosColl.insert({_id: 5}, {writeConcern: {w: "majority"}}));
assert.commandWorked(mongosColl.insert({_id: 25}, {writeConcern: {w: "majority"}}));

cst.assertNextChangesEqualUnordered({
    cursor: changeStream,
    expectedChanges: [insertEvent(-5), insertEvent(5), insertEvent(25)],
});

assert.commandWorked(mongosColl.insert({_id: 16}, {writeConcern: {w: "majority"}}));

// Now migrate a chunk to the new shard and verify the stream continues to return results
// from both before and after the migration.
jsTestLog("Migrating [10, MaxKey] chunk to new shard.");
assert.commandWorked(
    mongos.adminCommand({
        moveChunk: mongosColl.getFullName(),
        find: {_id: 20},
        to: "newShard",
        _waitForDelete: true,
    }),
);
assert.commandWorked(mongosColl.insert({_id: -6}, {writeConcern: {w: "majority"}}));
assert.commandWorked(mongosColl.insert({_id: 6}, {writeConcern: {w: "majority"}}));
assert.commandWorked(mongosColl.insert({_id: 26}, {writeConcern: {w: "majority"}}));

cst.assertNextChangesEqualUnordered({
    cursor: changeStream,
    expectedChanges: [insertEvent(16), insertEvent(-6), insertEvent(6), insertEvent(26)],
});
cst.assertNoChange(changeStream);

st.stop();
newShard.stopSet();
