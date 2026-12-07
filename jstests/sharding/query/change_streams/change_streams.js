// Tests the behavior of change streams on sharded collections.
// @tags: [
//   # Asserts that dropping the watched collection invalidates the stream; collection-scope-only.
//   do_not_run_in_whole_db_passthrough,
//   do_not_run_in_whole_cluster_passthrough,
//   requires_majority_read_concern,
//   uses_change_streams,
// ]
import {assertErrorCode} from "jstests/aggregation/extras/utils.js";
import {ChangeStreamTest} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {PersistenceProviderUtil} from "jstests/libs/server-rss/persistence_provider_util.js";
import {assertDropCollection} from "jstests/libs/collection_drop_recreate.js";

function runTest(collName, shardKey) {
    const st = new ShardingTest({
        shards: 2,
        config: 1,
        rs: {
            nodes: 1,
            // Intentionally disable the periodic no-op writer in order to allow the test have
            // control of advancing the cluster time. For when it is enabled later in the test,
            // use a higher frequency for periodic noops to speed up the test.
            setParameter: {periodicNoopIntervalSecs: 1, writePeriodicNoops: false},
        },
    });

    const mongosDB = st.s0.getDB(jsTestName());
    assert.commandWorked(
        st.s0.adminCommand({enableSharding: mongosDB.getName(), primaryShard: st.shard0.shardName}),
    );

    const mongosColl = mongosDB[collName];

    //
    // Test that the config server is running with {periodicNoopIntervalSecs: 1}. This ensures that
    // the config server does not unduly delay a change stream despite its low write rate.
    //
    // Note that we only test this for ASC fixtures, as non ASC fixtures do this with a different parameter.
    //
    if (
        PersistenceProviderUtil.allNodesHavePropertyWithValue(
            st.s0,
            "supportsLocalCollections",
            true,
        )
    ) {
        const noopPeriod = assert.commandWorked(
            st.configRS.getPrimary().adminCommand({getParameter: 1, periodicNoopIntervalSecs: 1}),
        );
        assert.eq(noopPeriod.periodicNoopIntervalSecs, 1, noopPeriod);
    }
    //
    // Sanity tests
    //

    // Test that $sort and $group are banned from running in a $changeStream pipeline.
    assertErrorCode(
        mongosDB.NegativeTest,
        [{$changeStream: {}}, {$sort: {operationType: 1}}],
        ErrorCodes.IllegalOperation,
    );
    assertErrorCode(
        mongosDB.NegativeTest,
        [{$changeStream: {}}, {$group: {_id: "$documentKey"}}],
        ErrorCodes.IllegalOperation,
    );

    // Test that using change streams with $out results in an error.
    assertErrorCode(
        mongosColl,
        [{$changeStream: {}}, {$out: "shouldntWork"}],
        ErrorCodes.IllegalOperation,
    );

    //
    // Main tests
    //

    function makeShardKey(value) {
        let obj = {};
        obj[shardKey] = value;
        return obj;
    }

    function makeShardKeyDocument(value, optExtraFields) {
        let obj = {};
        if (shardKey !== "_id") obj["_id"] = value;
        obj[shardKey] = value;
        return Object.assign(obj, optExtraFields);
    }

    const ns = {db: mongosDB.getName(), coll: mongosColl.getName()};

    const cst = new ChangeStreamTest(mongosDB);

    const insertEvent = (value, optExtraFields) => {
        const doc = makeShardKeyDocument(value, optExtraFields);
        return {documentKey: doc, fullDocument: doc, ns, operationType: "insert"};
    };

    const updateEvent = (value) => ({
        operationType: "update",
        ns,
        documentKey: makeShardKeyDocument(value),
        updateDescription: {updatedFields: {b: 2}, removedFields: [], truncatedArrays: []},
    });

    // Shards the test collection and splits it into 2 chunks:
    //  [MinKey, 0) - shard0, [0, MaxKey) - shard1
    const shardCollection = () =>
        st.shardColl(
            mongosColl,
            makeShardKey(1) /* shard key */,
            makeShardKey(0) /* split at */,
            makeShardKey(1) /* move to shard 1 */,
        );

    const dropEvent = {operationType: "drop", ns};
    const invalidateEvent = {operationType: "invalidate"};

    const assertDropThenInvalidate = (cursor) =>
        cst.assertNextChangesEqual({
            cursor,
            expectedChanges: [dropEvent, invalidateEvent],
            expectInvalidate: true,
        });

    const insert = (value, optExtraFields) =>
        assert.commandWorked(mongosColl.insert(makeShardKeyDocument(value, optExtraFields)));

    // Inserts with majority write concern, so that the write is known to be replicated even though
    // the replica sets have only one node.
    const insertMajority = (value, optExtraFields) =>
        assert.commandWorked(
            mongosColl.insert(makeShardKeyDocument(value, optExtraFields), {
                writeConcern: {w: "majority"},
            }),
        );

    jsTest.log.info("Testing change streams with shard key " + shardKey);
    shardCollection();

    // Write a document to each chunk.
    insert(-1);
    insert(1);

    let cursor = cst.startWatchingChanges({
        pipeline: [{$changeStream: {}}],
        collection: mongosColl,
    });

    // Test that all changes are eventually visible on the stream. Under the transaction override
    // consecutive writes may be grouped into a single transaction and delivered atomically, so the
    // events are compared as a multiset rather than in issue order.
    insert(1000);
    insert(-1000);

    // Extra ping over the admin db to ensure we flush the pending txn.
    assert.commandWorked(mongosDB.adminCommand({ping: 1}));

    // Because the periodic noop writer is disabled, do another write to shard 0 in order to
    // advance that shard's clock and enabling the stream to return the earlier write to shard 1
    insert(1001);
    cst.assertNextChangesEqualUnordered({
        cursor,
        expectedChanges: [insertEvent(1000), insertEvent(-1000)],
    });

    // Test that all changes are eventually visible due to the periodic noop writer.
    for (const rs of [st.rs0, st.rs1]) {
        assert.commandWorked(
            rs.getPrimary().adminCommand({setParameter: 1, writePeriodicNoops: true}),
        );
    }

    cst.assertNextChangesEqual({cursor, expectedChanges: [insertEvent(1001)]});
    cst.cleanUp();

    jsTest.log.info("Testing multi-update change streams with shard key " + shardKey);
    insert(10, {a: 0, b: 0});
    insert(-10, {a: 0, b: 0});
    cursor = cst.startWatchingChanges({
        pipeline: [{$changeStream: {}}],
        collection: mongosColl,
    });

    assert.commandWorked(mongosColl.update({a: 0}, {$set: {b: 2}}, {multi: true}));

    // The multi-update events can be observed in any order, depending on the clusterTime at which
    // they are written on each shard.
    cst.assertNextChangesEqualUnordered({
        cursor,
        expectedChanges: [updateEvent(-10), updateEvent(10)],
    });
    cst.cleanUp();

    // Test that it is legal to open a change stream, even if the
    // 'internalQueryProhibitMergingOnMongos' parameter is set.
    assert.commandWorked(
        st.s0.adminCommand({setParameter: 1, internalQueryProhibitMergingOnMongoS: true}),
    );
    let tempCursor = assert.doesNotThrow(() => mongosColl.aggregate([{$changeStream: {}}]));
    tempCursor.close();
    assert.commandWorked(
        st.s0.adminCommand({setParameter: 1, internalQueryProhibitMergingOnMongoS: false}),
    );

    assert.commandWorked(mongosColl.remove({}));
    // We awaited the replication of the first write, so the change stream shouldn't return it.
    // Use { w: "majority" } to deal with journaling correctly, even though we only have one
    // node.
    insertMajority(0, {a: 1});

    cursor = cst.startWatchingChanges({
        pipeline: [{$changeStream: {}}],
        collection: mongosColl,
    });
    cst.assertNoChange(cursor);

    // Drop the collection and test that we return a "drop" followed by an "invalidate" entry
    // and close the cursor.
    jsTest.log.info(
        "Testing getMore command closes cursor for invalidate entries with shard key" + shardKey,
    );
    assertDropCollection(mongosDB, collName);
    assertDropThenInvalidate(cursor);

    jsTest.log.info(
        "Testing aggregate command closes cursor for invalidate entries with shard key" + shardKey,
    );
    shardCollection();

    // Write one document to each chunk.
    insertMajority(-1);
    insertMajority(1);

    cursor = cst.startWatchingChanges({
        pipeline: [{$changeStream: {}}],
        collection: mongosColl,
    });
    cst.assertNoChange(cursor);

    // Store a valid resume token before dropping the collection, to be used later in the test.
    // The two inserts land on different shards, so they may be observed in any order.
    insertMajority(-2);
    insertMajority(2);

    const resumeEvents = cst.assertNextChangesEqualUnordered({
        cursor,
        expectedChanges: [insertEvent(-2), insertEvent(2)],
    });
    const resumeToken = resumeEvents[0]._id;
    // Resuming from the first observed event, the other insert is the only remaining insert event
    // the resumed streams will see before the drop.
    const remainingValue = resumeEvents[0].documentKey._id === -2 ? 2 : -2;

    assertDropCollection(mongosDB, collName);

    // The original cursor already observed both inserts above, so only the drop and the
    // invalidate entries are left.
    assertDropThenInvalidate(cursor);

    // With an explicit collation, test that we can resume from before the collection drop.
    cursor = cst.startWatchingChanges({
        pipeline: [{$changeStream: {resumeAfter: resumeToken}}],
        collection: mongosColl,
        aggregateOptions: {collation: {locale: "simple"}},
    });
    cst.assertNextChangesEqual({
        cursor,
        expectedChanges: [insertEvent(remainingValue), dropEvent, invalidateEvent],
        expectInvalidate: true,
    });

    // Test that we can resume from before the collection drop without an explicit collation.
    assert.commandWorked(
        mongosDB.runCommand({
            aggregate: mongosColl.getName(),
            pipeline: [{$changeStream: {resumeAfter: resumeToken}}],
            cursor: {},
        }),
    );

    st.stop();
}

runTest("with_id_shard_key", "_id");
runTest("with_non_id_shard_key", "non_id");
