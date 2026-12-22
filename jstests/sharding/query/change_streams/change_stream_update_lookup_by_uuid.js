/**
 * Tests the UUID-keyed updateLookup on a sharded cluster. The supported case opens the stream
 * directly against the shard that holds the collection, mirroring Atlas Search: a direct-shard
 * collection stream gets AlwaysLocalEligibility. Streams opened through mongos are rejected
 * because a UUID acquisition carries no shard version and cannot validate shard placement.
 *
 * Covers:
 *  - the direct-shard rename case: an update event consumed after the collection was renamed
 *    still reports the stored document (found under the collection's new name);
 *  - the direct-shard migration case: the lookup still finds the document on the new chunk owner;
 *  - the shardCollection/reshardCollection cases: UUID lookup after sharding finds the document;
 *  - the routed case: the option is rejected at aggregate time.
 */
import {
    assertCreateCollection,
    assertDropCollection,
} from "jstests/libs/collection_drop_recreate.js";
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    ChangeStreamWatchMode,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

describe("change stream updateLookup by collection UUID on a shard", function () {
    let st;
    let shardDb;
    const collName = "coll";
    const shardedDbName = jsTestName() + "_migration";

    before(function () {
        // Two shards so a chunk can move between them. A single shared fixture matters: two
        // ShardingTests with the same name would reset each other's dbpaths while still running.
        st = new ShardingTest({
            shards: 2,
            mongos: 1,
            rs: {nodes: 1, setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1}},
        });
        // The rename case streams directly from shard0, as Atlas Search does.
        shardDb = st.rs0.getPrimary().getDB(jsTestName());
    });

    beforeEach(function () {
        assertCreateCollection(shardDb, collName);
    });

    afterEach(function () {
        // Drop the mongos-side sharded collection first: it shares the connection that owns the
        // migration case's writes, so the transaction passthrough commits there before any
        // non-transactional command on the shard connection.
        assertDropCollection(st.s.getDB(shardedDbName), collName);
        assertDropCollection(shardDb, collName);
        assertDropCollection(shardDb, collName + "_renamed");
    });

    after(function () {
        st.stop();
    });

    it("finds the stored document after the collection was renamed", function () {
        const coll = shardDb.getCollection(collName);
        assert.commandWorked(coll.insert({_id: 1, marker: "before"}));

        withChangeStreamTest(shardDb, (cst) => {
            const cursor = cst.getChangeStream({
                watchMode: ChangeStreamWatchMode.kCollection,
                coll: coll,
                options: {fullDocument: "updateLookup", updateLookupTarget: "uuid"},
            });

            // Update, then rename before the event is consumed: the lookup resolves the event's
            // collection UUID, so it finds the document under the collection's new name. The
            // collection-level stream also reports the rename.
            assert.commandWorked(coll.update({_id: 1}, {$set: {marker: "after"}}));
            assert.commandWorked(coll.renameCollection(collName + "_renamed"));
            FixtureHelpers.awaitLastOpCommitted(shardDb);

            const ns = {db: shardDb.getName(), coll: collName};
            cst.assertNextChangesEqual({
                cursor,
                expectedChanges: [
                    {
                        documentKey: {_id: 1},
                        fullDocument: {_id: 1, marker: "after"},
                        ns,
                        operationType: "update",
                    },
                    {
                        operationType: "rename",
                        ns,
                        to: {db: shardDb.getName(), coll: collName + "_renamed"},
                    },
                ],
            });
        });
    });

    it("finds the stored document after a chunk migration", function () {
        const mongosDb = st.s.getDB(shardedDbName);
        const mongosColl = mongosDb.getCollection(collName);
        assertDropCollection(mongosDb, collName);
        assertCreateCollection(mongosDb, collName);
        assert.commandWorked(
            st.s.adminCommand({shardCollection: mongosColl.getFullName(), key: {_id: 1}}),
        );
        assert.commandWorked(mongosColl.insert({_id: 1, marker: "before"}));
        assert.commandWorked(
            st.s.adminCommand({split: mongosColl.getFullName(), middle: {_id: 0}}),
        );
        assert.commandWorked(
            st.s.adminCommand({
                moveChunk: mongosColl.getFullName(),
                find: {_id: 1},
                to: st.shard1.shardName,
            }),
        );
        FixtureHelpers.awaitLastOpCommitted(mongosDb);

        const shardDb = st.rs1.getPrimary().getDB(shardedDbName);
        withChangeStreamTest(shardDb, (cst) => {
            const cursor = cst.getChangeStream({
                watchMode: ChangeStreamWatchMode.kCollection,
                coll: shardDb.getCollection(collName),
                options: {fullDocument: "updateLookup", updateLookupTarget: "uuid"},
            });

            assert.commandWorked(mongosColl.update({_id: 1}, {$set: {marker: "after"}}));
            FixtureHelpers.awaitLastOpCommitted(mongosDb);

            cst.assertNextChangesEqual({
                cursor,
                expectedChanges: [
                    {
                        documentKey: {_id: 1},
                        fullDocument: {_id: 1, marker: "after"},
                        ns: {db: shardedDbName, coll: collName},
                        operationType: "update",
                    },
                ],
            });
        });
    });

    it("finds the stored document after shardCollection", function () {
        const mongosDb = st.s.getDB(shardedDbName);
        const mongosColl = mongosDb.getCollection(collName);
        assertDropCollection(mongosDb, collName);
        assertCreateCollection(mongosDb, collName);
        assert.commandWorked(mongosColl.insert({_id: 1, marker: "before"}));
        assert.commandWorked(
            st.s.adminCommand({shardCollection: mongosColl.getFullName(), key: {_id: 1}}),
        );
        assert.commandWorked(
            st.s.adminCommand({
                moveChunk: mongosColl.getFullName(),
                find: {_id: 1},
                to: st.shard0.shardName,
            }),
        );
        FixtureHelpers.awaitLastOpCommitted(mongosDb);

        const shardDb = st.rs0.getPrimary().getDB(shardedDbName);
        withChangeStreamTest(shardDb, (cst) => {
            const cursor = cst.getChangeStream({
                watchMode: ChangeStreamWatchMode.kCollection,
                coll: shardDb.getCollection(collName),
                options: {fullDocument: "updateLookup", updateLookupTarget: "uuid"},
            });

            assert.commandWorked(mongosColl.update({_id: 1}, {$set: {marker: "after"}}));
            FixtureHelpers.awaitLastOpCommitted(mongosDb);

            cst.assertNextChangesEqual({
                cursor,
                expectedChanges: [
                    {
                        documentKey: {_id: 1},
                        fullDocument: {_id: 1, marker: "after"},
                        ns: {db: shardedDbName, coll: collName},
                        operationType: "update",
                    },
                ],
            });
        });
    });

    it("finds the stored document after reshardCollection", function () {
        const mongosDb = st.s.getDB(shardedDbName);
        const mongosColl = mongosDb.getCollection(collName);
        assertDropCollection(mongosDb, collName);
        assertCreateCollection(mongosDb, collName);
        assert.commandWorked(mongosColl.insert({_id: 1, marker: "before"}));
        assert.commandWorked(
            st.s.adminCommand({shardCollection: mongosColl.getFullName(), key: {_id: 1}}),
        );
        assert.commandWorked(
            st.s.adminCommand({
                reshardCollection: mongosColl.getFullName(),
                key: {_id: 1},
                numInitialChunks: 2,
            }),
        );
        assert.commandWorked(
            st.s.adminCommand({
                moveChunk: mongosColl.getFullName(),
                find: {_id: 1},
                to: st.shard0.shardName,
            }),
        );
        FixtureHelpers.awaitLastOpCommitted(mongosDb);

        const shardDb = st.rs0.getPrimary().getDB(shardedDbName);
        withChangeStreamTest(shardDb, (cst) => {
            const cursor = cst.getChangeStream({
                watchMode: ChangeStreamWatchMode.kCollection,
                coll: shardDb.getCollection(collName),
                options: {fullDocument: "updateLookup", updateLookupTarget: "uuid"},
            });

            assert.commandWorked(mongosColl.update({_id: 1}, {$set: {marker: "after"}}));
            FixtureHelpers.awaitLastOpCommitted(mongosDb);

            cst.assertNextChangesEqual({
                cursor,
                expectedChanges: [
                    {
                        documentKey: {_id: 1},
                        fullDocument: {_id: 1, marker: "after"},
                        ns: {db: shardedDbName, coll: collName},
                        operationType: "update",
                    },
                ],
            });
        });
    });

    it("rejects the UUID target when the stream is opened through mongos", function () {
        const mongosDb = st.s.getDB(shardedDbName);
        withChangeStreamTest(mongosDb, (cst) => {
            assert.throwsWithCode(
                () =>
                    cst.getChangeStream({
                        watchMode: ChangeStreamWatchMode.kCollection,
                        coll: mongosDb.getCollection(collName),
                        options: {fullDocument: "updateLookup", updateLookupTarget: "uuid"},
                    }),
                13996809,
            );
        });
    });
});
