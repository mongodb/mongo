/**
 * Tests that inserting more than 10% of the documents a collection had when PSAME last asked to
 * refresh its persistent statistics, or first tracked it, asks again.
 *
 * @tags: [
 *   featureFlagPersistentStats,
 *   requires_replication,
 *   requires_sharding,
 *   requires_fcv_91,
 * ]
 */

import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

const setParameter = {
    // TODO SERVER-140665: Remove once featureFlagPSAME is removed.
    featureFlagPSAME: true,
    featureFlagPersistentStats: true,
};

// 'router' takes the writes and commands, 'shard' holds the collections and so the PSAME queue.
const topologies = [
    {
        name: "a replica set",
        start() {
            const rst = new ReplSetTest({nodes: 1, nodeOptions: {setParameter}});
            rst.startSet();
            rst.initiate();
            return {router: rst.getPrimary(), shard: rst.getPrimary(), stop: () => rst.stopSet()};
        },
    },
    {
        name: "a sharded cluster",
        start() {
            const st = new ShardingTest({
                shards: 1,
                rs: {nodes: 1},
                other: {rsOptions: {setParameter}},
            });
            return {router: st.s, shard: st.rs0.getPrimary(), stop: () => st.stop()};
        },
    },
    {
        name: "a standalone",
        start() {
            const conn = MongoRunner.runMongod({setParameter});
            return {router: conn, shard: conn, stop: () => MongoRunner.stopMongod(conn)};
        },
    },
];

for (const topology of topologies) {
    describe(`PSAME staleness tracker on ${topology.name}`, function () {
        let cluster;
        let db;

        function insertDocs(coll, numDocs) {
            assert.commandWorked(coll.insertMany(Array.from({length: numDocs}, () => ({}))));
        }

        function psameQueueDepth() {
            return assert.commandWorked(cluster.shard.adminCommand({serverStatus: 1})).metrics
                .persistentStats.PSAME.queueDepth;
        }

        // Nothing pops the PSAME queue yet, so each scheduled refresh stays in it.
        function assertScheduledRefreshes(queueDepthBefore, expectedRefreshes, msg) {
            const queueDepth = psameQueueDepth();
            assert.eq(queueDepth - queueDepthBefore, expectedRefreshes, msg, {
                queueDepthBefore,
                queueDepth,
            });
        }

        function setPSAMEEnabled(enabled) {
            assert.commandWorked(
                cluster.router.adminCommand({
                    setClusterParameter: {persistentStatsAutomation: {enabled}},
                }),
            );
        }

        before(function () {
            cluster = topology.start();
            db = cluster.router.getDB(jsTestName());
        });

        afterEach(function () {
            setPSAMEEnabled(false);
        });

        after(function () {
            cluster.stop();
        });

        it("keeps counting, but does not schedule refreshes, while PSAME is disabled", function () {
            setPSAMEEnabled(false);
            const coll = db.disabled;
            const queueDepthBefore = psameQueueDepth();
            // Tracked with the 100 docs the insert left, which make it stale right away.
            insertDocs(coll, 100);
            assertScheduledRefreshes(queueDepthBefore, 0, "PSAME is disabled");

            setPSAMEEnabled(true);
            insertDocs(coll, 10);
            assertScheduledRefreshes(
                queueDepthBefore,
                0,
                "10 of the 100 docs since the reset while PSAME was disabled is not past 10%",
            );
            insertDocs(coll, 1);
            assertScheduledRefreshes(queueDepthBefore, 1, "11 of 100 docs written is past 10%");
        });

        it("schedules a refresh once more than 10% of the collection is inserted", function () {
            const coll = db.stale;
            const queueDepthBefore = psameQueueDepth();
            insertDocs(coll, 100);
            setPSAMEEnabled(true);

            insertDocs(coll, 10);
            assertScheduledRefreshes(queueDepthBefore, 0, "10 of 100 docs written is not past 10%");

            insertDocs(coll, 1);
            assertScheduledRefreshes(queueDepthBefore, 1, "11 of 100 docs written is past 10%");

            insertDocs(coll, 11);
            assertScheduledRefreshes(
                queueDepthBefore,
                1,
                "11 of 111 docs written since the last refresh is not past 10%",
            );
            insertDocs(coll, 1);
            assertScheduledRefreshes(
                queueDepthBefore,
                2,
                "12 of 111 docs written since the last refresh is past 10%",
            );
        });
    });
}
