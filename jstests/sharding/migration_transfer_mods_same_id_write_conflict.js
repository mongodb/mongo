/**
 * Verifies that a migration whose transferMods upsert hits a write conflict still aborts, instead
 * of overwriting a document with the same _id that was inserted into the recipient's own range
 * after the _id uniqueness check ran.
 */
import {
    migrateStepNames,
    moveChunkParallel,
    pauseMigrateAtStep,
    unpauseMigrateAtStep,
    waitForMigrateStep,
} from "jstests/libs/chunk_manipulation_util.js";
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {CreateShardedCollectionUtil} from "jstests/sharding/libs/create_sharded_collection_util.js";

describe("transferMods upsert retried after a write conflict", function () {
    let staticMongod;
    let st;
    let coll;

    before(function () {
        staticMongod = MongoRunner.runMongod({});
        st = new ShardingTest({shards: 2, mongos: 1, other: {enableBalancer: false}});
        coll = st.s.getDB("test").getCollection("coll");

        CreateShardedCollectionUtil.shardCollectionWithChunks(coll, {skey: 1}, [
            {min: {skey: MinKey}, max: {skey: 0}, shard: st.shard0.shardName},
            {min: {skey: 0}, max: {skey: MaxKey}, shard: st.shard1.shardName},
        ]);
    });

    after(function () {
        st.stop();
        MongoRunner.stopMongod(staticMongod);
    });

    it("aborts the migration and keeps the acknowledged recipient write", function () {
        const id = "x";

        pauseMigrateAtStep(st.shard1, migrateStepNames.cloned);

        const joinMoveChunk = moveChunkParallel(
            staticMongod,
            st.s.host,
            {skey: -1},
            null,
            coll.getFullName(),
            st.shard1.shardName,
            false /* expectSuccess */,
        );

        waitForMigrateStep(st.shard1, migrateStepNames.cloned);

        assert.commandWorked(coll.insert({_id: id, skey: -1, v: "donor"}));

        const hangAfterCheck = configureFailPoint(
            st.rs1.getPrimary(),
            "migrateThreadHangAfterTransferModsOverrideCheck",
        );
        unpauseMigrateAtStep(st.shard1, migrateStepNames.cloned);
        // Wait for the recipient to pass the _id check and pause before the upsert
        hangAfterCheck.wait();

        // Interleave a client insert on a document in the other
        // range with the same `_id` as the donor document
        assert.commandWorked(
            coll.insert({_id: id, skey: 20, v: "recipient"}, {writeConcern: {w: "majority"}}),
        );

        hangAfterCheck.off();

        // The migration must abort and leave the recipient's write intact
        joinMoveChunk();

        const recipientDocs = st.shard1.getCollection(coll.getFullName()).find({_id: id}).toArray();
        assert.eq(1, recipientDocs.length, "unexpected recipient docs", {recipientDocs});
        assert.eq({_id: id, skey: 20, v: "recipient"}, recipientDocs[0]);

        const donorDocs = st.shard0.getCollection(coll.getFullName()).find({_id: id}).toArray();
        assert.eq(1, donorDocs.length, "unexpected donor docs", {donorDocs});
        assert.eq("donor", donorDocs[0].v);
    });
});
