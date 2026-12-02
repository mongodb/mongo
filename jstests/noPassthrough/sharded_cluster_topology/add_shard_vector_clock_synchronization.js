/**
 * Tests vector clock synchronization between the config server and a replica set being added with
 * addShard. The current implementation begins gossiping as soon as the coordinator reaches the
 * kPrepareNewShard phase. This exact location is not required for correctness; the requirements
 * are that gossiping does not begin before authentication of the shard and that gossiping starts
 * soon enough to provide causal consistency between the final write on the shard and the
 * config.shards insert.
 *
 * @tags: [
 *   # The test intentionally starts a cluster with a dedicated config server and no shards.
 *   config_shard_incompatible,
 * ]
 */

import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {afterEach, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

// Seconds the replica set's cluster time is bumped ahead of its wall clock; large enough that the
// config server's own cluster time cannot catch up during the test run.
const kClusterTimeAheadSecs = 60;

function getClusterTime(conn) {
    const res = assert.commandWorked(conn.getDB("admin").runCommand({hello: 1}));
    assert(
        res.hasOwnProperty("$clusterTime"),
        "Expected the command reply to contain a $clusterTime, got: " + tojson(res),
    );
    return res.$clusterTime.clusterTime;
}

// Gossips a cluster time 'aheadSecs' ahead of the node behind 'conn' via a client command (servers
// adopt client cluster times within maxAcceptableLogicalClockDriftSecs of their wall clock; see
// VectorClock::gossipIn). Returns the node's new cluster time.
function bumpClusterTime(conn, aheadSecs) {
    const currentClusterTime = getClusterTime(conn);
    const targetClusterTime = new Timestamp(currentClusterTime.getTime() + aheadSecs, 0);
    assert.commandWorked(
        conn.getDB("admin").runCommand({hello: 1, $clusterTime: {clusterTime: targetClusterTime}}),
    );

    const newClusterTime = getClusterTime(conn);
    assert.gte(
        newClusterTime,
        targetClusterTime,
        "Expected the node's cluster time to be at least " +
            tojson(targetClusterTime) +
            " after bumping it, got: " +
            tojson(newClusterTime),
    );
    return newClusterTime;
}

describe("addShard coordinator synchronizes vector clocks with the new shard", function () {
    beforeEach(function () {
        this.st = new ShardingTest({
            name: jsTestName(),
            mongos: 1,
            config: 1,
            shards: 0,
        });

        this.rs = new ReplSetTest({name: jsTestName() + "_rs", nodes: 1});
        this.rs.startSet({shardsvr: ""});
        this.rs.initiate();
    });

    afterEach(function () {
        this.st.stop();
        this.rs.stopSet();
    });

    /**
     * This test acts as a unit test for the add shard behavior, ensuring that gossiping starts at
     * the intended place. This is to ensure that any changes to this behavior are intentional.
     */
    it("advances the config server's vector clock only once the shard is initialized", function () {
        const st = this.st;
        const rs = this.rs;

        jsTest.log.info("Bumping the cluster time of the replica set being added");
        const rsBumpedClusterTime = bumpClusterTime(rs.getPrimary(), kClusterTimeAheadSecs);

        const configPrimary = st.configRS.getPrimary();
        assert.lt(
            getClusterTime(configPrimary),
            rsBumpedClusterTime,
            "The config server's vector clock should be behind the replica set's" +
                " bumped cluster time before addShard is run",
        );

        jsTest.log.info("Running addShard, pausing on entry to the prepareNewShard phase");
        const prepareNewShardFp = configureFailPoint(
            configPrimary,
            "suspendDDLCoordinatorOnPhase",
            {operationType: "addShard", phase: "prepareNewShard"},
        );
        const awaitResult = startParallelShell(
            funWithArgs(function (url) {
                assert.commandWorked(db.adminCommand({addShard: url}));
            }, rs.getURL()),
            st.s.port,
        );
        prepareNewShardFp.wait();

        assert.lt(
            getClusterTime(configPrimary),
            rsBumpedClusterTime,
            "The config server's vector clock must not have adopted the replica set's cluster" +
                " time while the addShard coordinator has only talked to the replica set on its" +
                " non-gossiping executor",
        );

        // Configure the next failpoint before releasing this one so the coordinator cannot run
        // past it while unpaused.
        jsTest.log.info("Resuming addShard, pausing after sharding initialization");
        const shardingInitFp = configureFailPoint(configPrimary, "hangAfterShardingInitialization");
        prepareNewShardFp.off();
        shardingInitFp.wait();

        // The shard identity has been installed over the coordinator's gossiping executor, so the
        // config server's vector clock must have converged with the replica set's cluster time by
        // now.
        assert.gte(
            getClusterTime(configPrimary),
            rsBumpedClusterTime,
            "The config server's vector clock did not converge with the replica set's cluster" +
                " time after the shard identity was installed on the replica set",
        );
        jsTest.log.info(
            "Config server cluster time: " +
                tojson(getClusterTime(configPrimary)) +
                ", replica set cluster time: " +
                tojson(rsBumpedClusterTime),
        );

        shardingInitFp.off();
        awaitResult();

        assert.eq(
            assert.commandWorked(st.s.adminCommand({listShards: 1})).shards.length,
            1,
            "Expected the replica set to be added as a shard",
        );
    });

    /**
     * This test validates that the write to config.shards always happens causally after the write of the
     * shard identity. This behavior is the external requirement that should not be changed.
     */
    it("writes config.shards with a cluster time higher than the shard identity document", function () {
        const st = this.st;
        const rs = this.rs;

        jsTest.log.info("Bumping the cluster time of the replica set being added");
        bumpClusterTime(rs.getPrimary(), kClusterTimeAheadSecs);

        jsTest.log.info("Running addShard without any interference");
        assert.commandWorked(st.s.adminCommand({addShard: rs.getURL()}));
        const listShardsAfter = assert.commandWorked(st.s.adminCommand({listShards: 1}));
        assert.eq(
            listShardsAfter.shards.length,
            1,
            "Expected the replica set to be added as a shard",
        );
        const shardName = listShardsAfter.shards[0]._id;

        // The write of the shard identity document is the insert into admin.system.version on the
        // new shard.
        const identityWriteEntries = rs
            .getPrimary()
            .getCollection("local.oplog.rs")
            .find({op: "i", ns: "admin.system.version", "o._id": "shardIdentity"})
            .toArray();
        assert.eq(
            identityWriteEntries.length,
            1,
            "Expected exactly one oplog entry for the insert of the shard identity document, got: " +
                tojson(identityWriteEntries),
        );

        // The config.shards insert is performed as part of a transaction, so it shows up in the
        // config server's oplog inside the applyOps of the transaction's commit entry.
        const shardsWriteEntries = st.configRS
            .getPrimary()
            .getCollection("local.oplog.rs")
            .find({
                op: "c",
                "o.applyOps": {
                    $elemMatch: {op: "i", ns: "config.shards", "o._id": shardName},
                },
            })
            .toArray();
        assert.eq(
            shardsWriteEntries.length,
            1,
            "Expected exactly one oplog entry for the insert of the new shard into config.shards, got: " +
                tojson(shardsWriteEntries),
        );

        const identityWriteTime = identityWriteEntries[0].ts;
        const shardsWriteTime = shardsWriteEntries[0].ts;
        assert.gt(
            shardsWriteTime,
            identityWriteTime,
            "The write to config.shards must carry a cluster time higher than the write of the shard" +
                " identity document on the new shard; config.shards write time: " +
                tojson(shardsWriteTime) +
                ", shard identity document write time: " +
                tojson(identityWriteTime),
        );
    });
});
