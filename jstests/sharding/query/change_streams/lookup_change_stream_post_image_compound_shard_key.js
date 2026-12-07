// Tests the behavior of looking up the post image for change streams on collections which are
// sharded with a compound shard key.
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

// Shard the test collection with a compound shard key: a, b, c. Then split it into two chunks,
// and put one chunk on each shard.
assert.commandWorked(
    mongosDB.adminCommand({shardCollection: mongosColl.getFullName(), key: {a: 1, b: 1, c: 1}}),
);

// Split the collection into 2 chunks:
// [{a: MinKey, b: MinKey, c: MinKey}, {a: 1,      b: MinKey, c: MinKey})
// and
// [{a: 1,      b: MinKey, c: MinKey}, {a: MaxKey, b: MaxKey, c: MaxKey}).
assert.commandWorked(
    mongosDB.adminCommand({split: mongosColl.getFullName(), middle: {a: 1, b: MinKey, c: MinKey}}),
);

// Move the upper chunk to shard 1.
assert.commandWorked(
    mongosDB.adminCommand({
        moveChunk: mongosColl.getFullName(),
        find: {a: 1, b: MinKey, c: MinKey},
        to: st.rs1.getURL(),
    }),
);

const changeStreamSingleColl = cst.startWatchingChanges({
    collection: mongosColl,
    pipeline: [{$changeStream: {fullDocument: "updateLookup"}}],
});
const changeStreamWholeDb = cst.startWatchingChanges({
    collection: 1,
    pipeline: [{$changeStream: {fullDocument: "updateLookup"}}],
});

const nDocs = 6;
const bValues = ["one", "two", "three", "four", "five", "six"];

// This shard key function results in 1/3rd of documents on shard0 and 2/3rds on shard1.
function shardKeyFromId(id) {
    return {a: id % 3, b: bValues[id], c: id % 2};
}

// Do some writes.
for (let id = 0; id < nDocs; ++id) {
    const documentKey = Object.merge({_id: id}, shardKeyFromId(id));
    assert.commandWorked(mongosColl.insert(documentKey));
    assert.commandWorked(mongosColl.update(documentKey, {$set: {updatedCount: 1}}));
}

[changeStreamSingleColl, changeStreamWholeDb].forEach(function (changeStream) {
    jsTestLog(`Testing updateLookup on namespace ${changeStream.ns}`);
    // The writes may be delivered interleaved across shards (and, under the transactions
    // passthrough, per-shard in transaction-commit blocks), so match the events unordered.
    const expectedChanges = [];
    for (let id = 0; id < nDocs; ++id) {
        expectedChanges.push({
            documentKey: Object.merge(shardKeyFromId(id), {_id: id}),
            fullDocument: Object.merge({_id: id}, shardKeyFromId(id)),
            ns: collNs,
            operationType: "insert",
        });
        expectedChanges.push({
            documentKey: Object.merge(shardKeyFromId(id), {_id: id}),
            fullDocument: Object.merge(shardKeyFromId(id), {_id: id, updatedCount: 1}),
            ns: collNs,
            operationType: "update",
        });
    }
    cst.assertNextChangesEqualUnordered({
        cursor: changeStream,
        expectedChanges: expectedChanges,
    });
});

// Test that the change stream can still see the updated post image, even if a chunk is
// migrated.
for (let id = 0; id < nDocs; ++id) {
    const documentKey = Object.merge({_id: id}, shardKeyFromId(id));
    assert.commandWorked(mongosColl.update(documentKey, {$set: {updatedCount: 2}}));
}

// Move the upper chunk back to shard 0.
assert.commandWorked(
    mongosDB.adminCommand({
        moveChunk: mongosColl.getFullName(),
        find: {a: 1, b: MinKey, c: MinKey},
        to: st.rs0.getURL(),
    }),
);

[changeStreamSingleColl, changeStreamWholeDb].forEach(function (changeStream) {
    jsTestLog(`Testing updateLookup after moveChunk on namespace ${changeStream.ns}`);
    // The writes may be delivered interleaved across shards (and, under the transactions
    // passthrough, per-shard in transaction-commit blocks), so match the events unordered.
    const expectedChanges = [];
    for (let id = 0; id < nDocs; ++id) {
        expectedChanges.push({
            documentKey: Object.merge(shardKeyFromId(id), {_id: id}),
            fullDocument: Object.merge(shardKeyFromId(id), {_id: id, updatedCount: 2}),
            ns: collNs,
            operationType: "update",
        });
    }
    cst.assertNextChangesEqualUnordered({
        cursor: changeStream,
        expectedChanges: expectedChanges,
    });
});

st.stop();
