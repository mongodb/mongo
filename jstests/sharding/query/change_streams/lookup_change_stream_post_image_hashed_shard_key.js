// Tests the behavior of looking up the post image for change streams on collections which are
// sharded with a hashed shard key.
// @tags: [
//   does_not_support_stepdowns,
//   requires_majority_read_concern,
//   uses_change_streams,
// ]

import {ChangeStreamTest} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

const st = new ShardingTest({
    shards: 2,
    enableBalancer: false,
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

// Shard the test collection on the field "shardKey".
assert.commandWorked(
    mongosDB.adminCommand({shardCollection: mongosColl.getFullName(), key: {shardKey: "hashed"}}),
);

// Make sure the negative chunk is on shard 0.
assert.commandWorked(
    mongosDB.adminCommand({
        moveChunk: mongosColl.getFullName(),
        bounds: [{shardKey: MinKey}, {shardKey: NumberLong("0")}],
        to: st.rs0.getURL(),
    }),
);

// Make sure the positive chunk is on shard 1.
assert.commandWorked(
    mongosDB.adminCommand({
        moveChunk: mongosColl.getFullName(),
        bounds: [{shardKey: NumberLong("0")}, {shardKey: MaxKey}],
        to: st.rs1.getURL(),
    }),
);

assert.soon(() => {
    let lastInserted = -1;
    let lastUpdated = -1;
    let resumeToken = "";
    let finished = false;

    while (!finished) {
        try {
            const changeStream = resumeToken
                ? cst.startWatchingChanges({
                      collection: mongosColl,
                      pipeline: [
                          {$changeStream: {fullDocument: "updateLookup", resumeAfter: resumeToken}},
                      ],
                  })
                : cst.startWatchingChanges({
                      collection: mongosColl,
                      pipeline: [{$changeStream: {fullDocument: "updateLookup"}}],
                  });
            resumeToken = changeStream._resumeToken;

            // Write enough documents that we likely have some on each shard. The hashed shard
            // key spreads the documents over the whole key space, so a few hundred documents
            // already reach both shards. Keep the count modest: the burn-in runs this test
            // repeatedly (with a long pause between the repetitions), and every document adds
            // an insert event, an update event and a post-image lookup.
            const nDocs = 100;
            for (let id = Math.min(lastInserted, lastUpdated) + 1; id < nDocs; ++id) {
                if (id > lastInserted) {
                    assert.commandWorked(mongosColl.insert({_id: id, shardKey: id}));
                    lastInserted = id;
                }
                if (id > lastUpdated) {
                    assert.commandWorked(
                        mongosColl.update({shardKey: id}, {$set: {updatedCount: 1}}),
                    );
                    lastUpdated = id;
                }
            }

            // The writes may be delivered interleaved across shards (and, under the
            // transactions passthrough, per-shard in transaction-commit blocks), so match the
            // events unordered.
            const expectedChanges = [];
            for (let id = 0; id < nDocs; ++id) {
                expectedChanges.push({
                    documentKey: {shardKey: id, _id: id},
                    fullDocument: {_id: id, shardKey: id},
                    ns: collNs,
                    operationType: "insert",
                });
                expectedChanges.push({
                    documentKey: {shardKey: id, _id: id},
                    fullDocument: {_id: id, shardKey: id, updatedCount: 1},
                    ns: collNs,
                    operationType: "update",
                });
            }
            cst.assertNextChangesEqualUnordered({
                cursor: changeStream,
                expectedChanges: expectedChanges,
            });
            finished = true;
        } catch (e) {
            // In a step down the changeStream may return QueryPlanKilled, which can be recovered
            if (!(ErrorCodes.isCursorInvalidatedError(e) || isRetryableError(e))) {
                throw e;
            }
        }
        return true;
    }
});

st.stop();
