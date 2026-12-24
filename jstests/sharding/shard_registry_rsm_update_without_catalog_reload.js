/**
 * A replica set monitor update on a warm mongos can update the addresses of a known shard while
 * reads of config.shards are unavailable.
 *
 * @tags: [requires_replication, requires_sharding]
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {reconfig} from "jstests/replsets/rslib.js";

describe("ShardRegistry replica set monitor updates", function () {
    let st;

    before(function () {
        st = new ShardingTest({
            shards: 1,
            config: 1,
            rs: {nodes: [{}, {rsConfig: {priority: 0}}]},
            configShard: false,
        });
    });

    after(function () {
        if (st) {
            st.stop();
        }
    });

    it("updates a warm router and serves reads while config.shards is unavailable", function () {
        const routerDB = st.s.getDB(jsTestName());
        const configPrimary = st.configRS.getPrimary();
        const shardName = st.shard0.shardName;
        const shardRS = st.rs0;
        const shardPrimary = shardRS.getPrimary();
        const shardSecondary = shardRS.getSecondary();
        const shardAddress = () => assert.commandWorked(st.s.adminCommand({getShardMap: 1})).map[shardName];

        const findDocument = () =>
            assert.commandWorked(routerDB.runCommand({find: "docs", filter: {_id: 1}, maxTimeMS: 5000}))
                .cursor.firstBatch;

        assert.commandWorked(
            routerDB.runCommand({insert: "docs", documents: [{_id: 1}], writeConcern: {w: "majority"}}));
        assert.eq([{_id: 1}], findDocument());

        const oldAddress = shardAddress();
        assert(oldAddress.includes(shardSecondary.host), "Expected both shard members", {oldAddress});

        const blockCatalogReads = configureFailPoint(configPrimary, "failCommand", {
            failCommands: ["find"],
            namespace: "config.shards",
            failInternalCommands: true,
            blockConnection: true,
            blockTimeMS: 1000,
            errorCode: ErrorCodes.InternalError,
        });

        try {
            assert.commandFailedWithCode(configPrimary.getDB("config").runCommand({find: "shards"}),
                                         ErrorCodes.InternalError);

            // Hiding the secondary makes the primary stop advertising it in hello. This changes the
            // connection string observed by the RSM without changing the cluster's list of shards.
            const config = assert.commandWorked(shardPrimary.adminCommand({replSetGetConfig: 1})).config;
            config.members.find(member => member.host === shardSecondary.host).hidden = true;
            reconfig(shardRS, config);

            // getShardMap reads local state. Wait for this observable effect of the RSM notification before
            // sending the find, so it cannot pass simply by running before the notification.
            const expectedAddress = shardRS.name + "/" + shardPrimary.host;
            assert.soon(() => shardAddress() === expectedAddress,
                        () => "Expected the local shard address to change from " + oldAddress + " to " +
                            expectedAddress + ", found " + shardAddress(),
                        30 * 1000);
            assert.eq([{_id: 1}], findDocument());
        } finally {
            blockCatalogReads.off();
        }
    });
});
