// Tests resuming change streams when shard key is changed.
//
// @tags: [
//   requires_fcv_53,
//   requires_majority_read_concern,
//   uses_change_streams,
// ]

import {
    assertChangeStreamEventsEqUnordered,
    ChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

const dbName = "testDB";
const collName = "testColl";

const st = new ShardingTest({
    shards: 2,
    rs: {
        nodes: 1,
        // Use the noop writer with a higher frequency for periodic noops to speed up the test.
        setParameter: {periodicNoopIntervalSecs: 1, writePeriodicNoops: true},
    },
});

const db = st.s.getDB(dbName);
const coll = db.getCollection(collName);
const cst = new ChangeStreamTest(db);

// Start watching changes using the ChangeStreamTest utility.
const csCursor = cst.startWatchingChanges({pipeline: [{$changeStream: {}}], collection: collName});

const docs = [
    {_id: 0, shardField1: 0, shardField2: 0},
    {_id: 1, shardField1: 1, shardField2: 0},
    {_id: 2, shardField1: 1, shardField2: 1},
    {_id: 3, shardField1: 0, shardField2: 1},
];
const docKeys = [
    {_id: 0},
    {shardField1: 1, _id: 1},
    {shardField1: 1, shardField2: 1, _id: 2},
    {shardField1: 0, shardField2: 1, _id: 3},
];

// Document inserted in unsharded collection.
assert.commandWorked(coll.insert(docs[0]));

// Document inserted in sharded collection.
assert.commandWorked(coll.createIndex({shardField1: 1}));
st.shardColl(
    collName,
    {shardField1: 1} /* Shard key */,
    {shardField1: 1} /* Split at */,
    {shardField1: 1} /* Move the chunk containing {shardField1: 1} to its own shard */,
    dbName,
    true /* Wait until documents orphaned by the move get deleted */,
);
assert.commandWorked(coll.insert(docs[1]));

// Document inserted in shard key refined collection.
assert.commandWorked(coll.createIndex({shardField1: 1, shardField2: 1}));
assert.commandWorked(
    db.adminCommand({
        refineCollectionShardKey: `${dbName}.${collName}`,
        key: {shardField1: 1, shardField2: 1},
    }),
);
assert.commandWorked(coll.insert(docs[2]));

// Insert one more document as a final sentinel, to ensure that there is always at least one visible
// event following the resume points we wish to test.
assert.commandWorked(coll.insert(docs[3]));

const verifyChanges = (cursor, expectedChanges) => {
    const changes = cst.getNextChanges(cursor, expectedChanges.length);
    // On a sharded cluster, cross-shard event order may not match client issue order, so compare
    // as a multiset. Each (fullDocument, documentKey) pair must match as a unit.
    assertChangeStreamEventsEqUnordered(changes, expectedChanges, (actual, expected) => ({
        fullDocument: actual.fullDocument,
        documentKey: actual.documentKey,
    }));
    return changes;
};

// Verify that we can resume from each change point.
const initialEvents = verifyChanges(
    csCursor,
    docs.map((doc, i) => ({fullDocument: doc, documentKey: docKeys[i]})),
);
initialEvents.forEach((change, i) => {
    const resumeCursor = cst.startWatchingChanges({
        pipeline: [{$changeStream: {resumeAfter: change._id}}],
        collection: collName,
    });
    // The expected suffix comes from the events as they were actually delivered
    // (initialEvents), not from the client-issue-ordered `docs` array, since cross-shard
    // event order may not match issue order.
    verifyChanges(
        resumeCursor,
        initialEvents.slice(i + 1).map((event) => ({
            fullDocument: event.fullDocument,
            documentKey: event.documentKey,
        })),
    );
});

cst.cleanUp();
st.stop();
