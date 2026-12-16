/**
 * Verifies that the shard catalog indexes needed by the ChunkReaper are created when upgrading to
 * an FCV that enables it, even though the shard catalog is already populated. Also verifies that a
 * shard can step up once they exist.
 *
 * @tags: [
 *   featureFlagChunkReaper,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {isDisagg} from "jstests/libs/oplog_truncation_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

describe("ChunkReaper shard catalog indexes across FCV transitions", function () {
    const dbName = "testDB";
    const collName = "testColl";
    const ns = `${dbName}.${collName}`;

    const kCollectionsIndexKey = {uuid: 1};
    const kChunksIndexKey = {shard: 1, onCurrentShardSince: 1, uuid: 1};

    function hasIndex(conn, collName, key) {
        return conn
            .getDB("config")
            .getCollection(collName)
            .getIndexes()
            .some((index) => bsonWoCompare(index.key, key) === 0);
    }

    function assertChunkReaperIndexes(shardRSs, expected) {
        for (const rs of shardRSs) {
            rs.awaitReplication();
            for (const node of rs.nodes) {
                assert.eq(
                    expected,
                    hasIndex(node, "shard.catalog.collections", kCollectionsIndexKey),
                    `shard.catalog.collections on ${node.host}`,
                );
                assert.eq(
                    expected,
                    hasIndex(node, "shard.catalog.chunks", kChunksIndexKey),
                    `shard.catalog.chunks on ${node.host}`,
                );
            }
        }
    }

    before(() => {
        this.st = new ShardingTest({shards: 2, rs: {nodes: 2}});
        this.shardRSs = [this.st.rs0, this.st.rs1];

        // Some suites (e.g. disaggregated storage) start the cluster at an older FCV, so make sure
        // the cluster is on the latest FCV, where the ChunkReaper is enabled.
        assert.commandWorked(
            this.st.s.adminCommand({setFeatureCompatibilityVersion: latestFCV, confirm: true}),
        );

        // Populate the shard catalogs of both shards.
        assert.commandWorked(
            this.st.s.adminCommand({
                enableSharding: dbName,
                primaryShard: this.st.shard0.shardName,
            }),
        );
        assert.commandWorked(this.st.s.adminCommand({shardCollection: ns, key: {_id: 1}}));
        assert.commandWorked(this.st.s.adminCommand({split: ns, middle: {_id: 0}}));
        assert.commandWorked(
            this.st.s.adminCommand({
                moveChunk: ns,
                find: {_id: 0},
                to: this.st.shard1.shardName,
                _waitForDelete: true,
            }),
        );
        for (const rs of this.shardRSs) {
            assert.lt(
                0,
                rs.getPrimary().getDB("config")["shard.catalog.chunks"].countDocuments({}),
            );
        }
    });

    after(() => {
        this.st.stop();
    });

    it("has the indexes on the latest FCV", () => {
        assertChunkReaperIndexes(this.shardRSs, true);
    });

    it("creates the indexes on the populated shard catalog when upgrading", () => {
        assert.commandWorked(
            this.st.s.adminCommand({setFeatureCompatibilityVersion: lastLTSFCV, confirm: true}),
        );

        // Simulate a shard catalog populated before the ChunkReaper existed.
        for (const rs of this.shardRSs) {
            const configDB = rs.getPrimary().getDB("config");
            assert.commandWorked(
                configDB["shard.catalog.collections"].dropIndex(kCollectionsIndexKey),
            );
            assert.commandWorked(configDB["shard.catalog.chunks"].dropIndex(kChunksIndexKey));
        }
        assertChunkReaperIndexes(this.shardRSs, false);

        assert.commandWorked(
            this.st.s.adminCommand({setFeatureCompatibilityVersion: latestFCV, confirm: true}),
        );
        assertChunkReaperIndexes(this.shardRSs, true);
    });

    it("steps up a new shard primary once the indexes exist", () => {
        if (isDisagg(this.st.rs0.getPrimary())) {
            jsTest.log.info(
                "Skipping step up: disaggregated storage shuts down the former primary",
            );
            return;
        }
        // Step up checks the shard catalog indexes, and can't build them on non-empty collections.
        for (const rs of this.shardRSs) {
            const secondary = rs.getSecondary();
            rs.stepUp(secondary);
            assert.eq(secondary, rs.getPrimary());
        }
        assertChunkReaperIndexes(this.shardRSs, true);
        assert.commandWorked(this.st.s.getDB(dbName)[collName].insert({_id: 1}));
    });
});
