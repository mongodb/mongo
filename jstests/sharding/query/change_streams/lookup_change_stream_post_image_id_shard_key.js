// Tests the behavior of looking up the post image for change streams on collections which are
// sharded with a key which is just the "_id" field.
// @tags: [
//   requires_majority_read_concern,
//   uses_change_streams,
// ]
import {ChangeStreamTest} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

const st = new ShardingTest({
    shards: 2,
    rs: {
        nodes: 1,
        // Use a higher frequency for periodic noops to speed up the test.
        setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
    },
});

const mongosDB = st.s0.getDB(jsTestName());
const mongosColl = mongosDB["coll"];
const cst = new ChangeStreamTest(mongosDB);
const collNs = {db: mongosDB.getName(), coll: mongosColl.getName()};

assert.commandWorked(mongosDB.dropDatabase());

// Enable sharding on the test DB and ensure its primary is st.shard0.shardName.
assert.commandWorked(
    mongosDB.adminCommand({enableSharding: mongosDB.getName(), primaryShard: st.rs0.getURL()}),
);

// Shard the test collection on _id.
assert.commandWorked(
    mongosDB.adminCommand({shardCollection: mongosColl.getFullName(), key: {_id: 1}}),
);

// Split the collection into 2 chunks: [MinKey, 0), [0, MaxKey).
assert.commandWorked(mongosDB.adminCommand({split: mongosColl.getFullName(), middle: {_id: 0}}));

// Move the [0, MaxKey) chunk to st.shard1.shardName.
assert.commandWorked(
    mongosDB.adminCommand({
        moveChunk: mongosColl.getFullName(),
        find: {_id: 1},
        to: st.rs1.getURL(),
    }),
);

// Write a document to each chunk.
assert.commandWorked(mongosColl.insert({_id: -1}));
assert.commandWorked(mongosColl.insert({_id: 1}));

const changeStream = cst.startWatchingChanges({
    collection: mongosColl,
    pipeline: [{$changeStream: {fullDocument: "updateLookup"}}],
});

// Do some writes.
assert.commandWorked(mongosColl.insert({_id: 1000}));
assert.commandWorked(mongosColl.insert({_id: -1000}));
assert.commandWorked(mongosColl.update({_id: 1000}, {$set: {updatedCount: 1}}));
assert.commandWorked(mongosColl.update({_id: -1000}, {$set: {updatedCount: 1}}));

// The writes may be delivered interleaved across shards (and, under the transactions
// passthrough, per-shard in transaction-commit blocks), so match the events unordered.
// Only the "_id" field is present in documentKey because the shard key is the _id.
cst.assertNextChangesEqualUnordered({
    cursor: changeStream,
    expectedChanges: [
        {documentKey: {_id: 1000}, fullDocument: {_id: 1000}, ns: collNs, operationType: "insert"},
        {
            documentKey: {_id: -1000},
            fullDocument: {_id: -1000},
            ns: collNs,
            operationType: "insert",
        },
        {
            documentKey: {_id: 1000},
            fullDocument: {_id: 1000, updatedCount: 1},
            ns: collNs,
            operationType: "update",
        },
        {
            documentKey: {_id: -1000},
            fullDocument: {_id: -1000, updatedCount: 1},
            ns: collNs,
            operationType: "update",
        },
    ],
});

// Test that the change stream can still see the updated post image, even if a chunk is
// migrated.
assert.commandWorked(mongosColl.update({_id: 1000}, {$set: {updatedCount: 2}}));
assert.commandWorked(mongosColl.update({_id: -1000}, {$set: {updatedCount: 2}}));

// Move the [500, MaxKey) sub-range back to shard0
assert.commandWorked(
    mongosDB.adminCommand({
        moveRange: mongosColl.getFullName(),
        min: {_id: 500},
        max: {_id: MaxKey},
        toShard: st.shard0.shardName,
    }),
);

cst.assertNextChangesEqualUnordered({
    cursor: changeStream,
    expectedChanges: [
        {
            documentKey: {_id: 1000},
            fullDocument: {_id: 1000, updatedCount: 2},
            ns: collNs,
            operationType: "update",
        },
        {
            documentKey: {_id: -1000},
            fullDocument: {_id: -1000, updatedCount: 2},
            ns: collNs,
            operationType: "update",
        },
    ],
});

st.stop();
