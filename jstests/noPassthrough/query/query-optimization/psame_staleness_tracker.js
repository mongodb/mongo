/**
 * Tests that writing more than 10% of the documents a collection had when PSAME last asked to
 * refresh its persistent statistics, or first tracked it, asks again.
 *
 * @tags: [
 *   featureFlagPersistentStats,
 *   requires_replication,
 *   requires_sharding,
 *   requires_fcv_91,
 * ]
 */

import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

// The periodic upserts into config.system.sessions would schedule refreshes of their own.
// TODO SERVER-140384: Remove once PSAME ignores non-user collections.
const noSessionsRefresh = {disableLogicalSessionCacheRefresh: true};
const setParameter = {
    // TODO SERVER-140665: Remove once featureFlagPSAME is removed.
    featureFlagPSAME: true,
    featureFlagPersistentStats: true,
    ttlMonitorSleepSecs: 1,
    ...noSessionsRefresh,
    // Keep scheduled refreshes queued so queue-depth assertions do not race with the worker.
    "failpoint.hangPSAMEWorkerBeforeDequeue": {mode: "alwaysOn"},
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
                other: {
                    rsOptions: {setParameter},
                    configOptions: {setParameter: noSessionsRefresh},
                    mongosOptions: {setParameter: noSessionsRefresh},
                },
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
            const firstI = coll.countDocuments({});
            assert.commandWorked(
                coll.insertMany(Array.from({length: numDocs}, (_, i) => ({i: firstI + i}))),
            );
        }

        function psameQueueDepth() {
            return assert.commandWorked(cluster.shard.adminCommand({serverStatus: 1})).metrics
                .persistentStats.PSAME.queueDepth;
        }

        // The pre-dequeue failpoint keeps scheduled refreshes queued, so the depth increase
        // equals the number of refreshes scheduled since 'queueDepthBefore'.
        function assertScheduledRefreshes(queueDepthBefore, expectedRefreshes, msg) {
            const queueDepth = psameQueueDepth();
            assert.eq(queueDepth - queueDepthBefore, expectedRefreshes, msg, {
                queueDepthBefore,
                queueDepth,
            });
        }

        // Enabling PSAME writes to, and so may schedule a refresh of, config.clusterParameters, so
        // the tests read the PSAME queue depth after enabling it.
        function setPSAMEEnabled(enabled) {
            assert.commandWorked(
                cluster.router.adminCommand({
                    setClusterParameter: {persistentStatsAutomation: {enabled}},
                }),
            );
        }

        // A router's DDL writes the state of its coordinator to small internal collections, which
        // would schedule enough refreshes to fill the PSAME queue.
        // TODO SERVER-140384: Run the DDL with PSAME enabled once it ignores non-user collections.
        function runDDLWithPSAMEDisabled(ddl) {
            setPSAMEEnabled(false);
            ddl();
            setPSAMEEnabled(true);
        }

        function bulkWrite(coll, ops) {
            return assert.commandWorked(
                cluster.router.adminCommand({
                    bulkWrite: 1,
                    ops,
                    nsInfo: [{ns: coll.getFullName()}],
                }),
            );
        }

        function findAndModify(coll, cmd) {
            return assert.commandWorked(
                coll.getDB().runCommand({findAndModify: coll.getName(), ...cmd}),
            );
        }

        function ttlPasses() {
            return assert.commandWorked(cluster.shard.adminCommand({serverStatus: 1})).metrics.ttl
                .passes;
        }

        // Runs 'setUp' while the TTL monitor is paused between passes, then lets it run one pass.
        // Returns what 'setUp' returns.
        function runTTLPassAfter(setUp) {
            const pausedTTLMonitor = configureFailPoint(
                cluster.shard,
                "hangTTLMonitorBetweenPasses",
            );
            try {
                pausedTTLMonitor.wait();
                const result = setUp();
                const passesBefore = ttlPasses();
                assert.commandWorked(
                    cluster.shard.adminCommand({
                        configureFailPoint: "hangTTLMonitorBetweenPasses",
                        mode: {skip: 1},
                    }),
                );
                assert.soon(() => ttlPasses() > passesBefore, "the TTL monitor did not run a pass");
                return result;
            } finally {
                pausedTTLMonitor.off();
            }
        }

        // Expired dates are in 1970 and the others in the future, all distinct.
        function expiryDates(numDates, numExpired) {
            const future = Date.now() + 24 * 60 * 60 * 1000;
            return Array.from(
                {length: numDates},
                (_, i) => new Date(i < numExpired ? i : future + i),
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
            try {
                assert.commandWorked(
                    cluster.shard.adminCommand({
                        configureFailPoint: "hangPSAMEWorkerBeforeDequeue",
                        mode: "off",
                    }),
                );
            } finally {
                cluster.stop();
            }
        });

        it("does not count the docs written while PSAME is disabled", function () {
            setPSAMEEnabled(false);
            const coll = db.disabled;
            insertDocs(coll, 100);
            insertDocs(coll, 10);
            setPSAMEEnabled(true);
            const queueDepthBefore = psameQueueDepth();

            insertDocs(coll, 1);
            assertScheduledRefreshes(
                queueDepthBefore,
                0,
                "1 of 111 docs written is not past 10%, the 10 written while PSAME was disabled don't count",
            );
            insertDocs(coll, 11);
            assertScheduledRefreshes(queueDepthBefore, 1, "12 of 111 docs written is past 10%");
        });

        it("schedules a refresh once more than 10% of the collection is inserted", function () {
            const coll = db.stale;
            setPSAMEEnabled(true);
            insertDocs(coll, 100);
            const queueDepthBefore = psameQueueDepth();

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

        it("schedules a refresh once more than 10% of the collection is updated", function () {
            const coll = db.updated;
            setPSAMEEnabled(true);
            insertDocs(coll, 100);
            const queueDepthBefore = psameQueueDepth();

            let res = assert.commandWorked(
                coll.updateMany({i: {$lt: 10}}, {$set: {updated: true}}),
            );
            assert.eq(res.modifiedCount, 10, "updateMany result", {res});
            assertScheduledRefreshes(queueDepthBefore, 0, "10 of 100 docs written is not past 10%");

            res = assert.commandWorked(coll.updateOne({i: 10}, {$set: {updated: true}}));
            assert.eq(res.modifiedCount, 1, "updateOne result", {res});
            assertScheduledRefreshes(queueDepthBefore, 1, "11 of 100 docs written is past 10%");
        });

        it("does not count the docs that an update leaves unchanged", function () {
            const coll = db.unchanged;
            setPSAMEEnabled(true);
            insertDocs(coll, 100);
            const queueDepthBefore = psameQueueDepth();

            // Every 'i' is already at least 0.
            const res = assert.commandWorked(coll.updateMany({}, {$max: {i: 0}}));
            assert.eq(res.matchedCount, 100, "updateMany result", {res});
            assert.eq(res.modifiedCount, 0, "updateMany result", {res});
            assertScheduledRefreshes(queueDepthBefore, 0, "no docs were written");
        });

        it("schedules a refresh once more than 10% of the collection is upserted", function () {
            const coll = db.upserted;
            setPSAMEEnabled(true);
            insertDocs(coll, 100);
            const queueDepthBefore = psameQueueDepth();

            const upsert = (i) => {
                const res = assert.commandWorked(
                    coll.updateOne({i}, {$set: {upserted: true}}, {upsert: true}),
                );
                assert.neq(res.upsertedId, undefined, "upsert result", {res});
            };
            for (let i = 100; i < 110; ++i) {
                upsert(i);
            }
            assertScheduledRefreshes(queueDepthBefore, 0, "10 of 100 docs written is not past 10%");

            upsert(110);
            assertScheduledRefreshes(queueDepthBefore, 1, "11 of 100 docs written is past 10%");
        });

        it("schedules a refresh once more than 10% of the collection is deleted", function () {
            const coll = db.deleted;
            setPSAMEEnabled(true);
            insertDocs(coll, 100);
            const queueDepthBefore = psameQueueDepth();

            let res = assert.commandWorked(coll.deleteMany({i: {$lt: 10}}));
            assert.eq(res.deletedCount, 10, "deleteMany result", {res});
            assertScheduledRefreshes(queueDepthBefore, 0, "10 of 100 docs written is not past 10%");

            res = assert.commandWorked(coll.deleteOne({i: 10}));
            assert.eq(res.deletedCount, 1, "deleteOne result", {res});
            assertScheduledRefreshes(queueDepthBefore, 1, "11 of 100 docs written is past 10%");
        });

        it("counts the docs that each bulkWrite operation writes", function () {
            const coll = db.bulk_written;
            setPSAMEEnabled(true);
            insertDocs(coll, 100);
            const queueDepthBefore = psameQueueDepth();

            let res = bulkWrite(coll, [
                {insert: 0, document: {i: 100}},
                {insert: 0, document: {i: 101}},
                {insert: 0, document: {i: 102}},
                {
                    update: 0,
                    filter: {i: {$lt: 3}},
                    updateMods: {$set: {updated: true}},
                    multi: true,
                },
                {update: 0, filter: {i: 103}, updateMods: {$set: {upserted: true}}, upsert: true},
                {delete: 0, filter: {i: {$gte: 97, $lt: 100}}, multi: true},
            ]);
            assert.eq(
                [res.nErrors, res.nInserted, res.nModified, res.nUpserted, res.nDeleted],
                [0, 3, 3, 1, 3],
                "bulkWrite result",
                {res},
            );
            assertScheduledRefreshes(queueDepthBefore, 0, "10 of 100 docs written is not past 10%");

            res = bulkWrite(coll, [{delete: 0, filter: {i: 3}, multi: false}]);
            assert.eq([res.nErrors, res.nDeleted], [0, 1], "bulkWrite result", {res});
            assertScheduledRefreshes(queueDepthBefore, 1, "11 of 100 docs written is past 10%");
        });

        it("counts the doc that each findAndModify writes", function () {
            const coll = db.found_and_modified;
            setPSAMEEnabled(true);
            insertDocs(coll, 100);
            const queueDepthBefore = psameQueueDepth();

            const update = (i) => {
                const cmds = [
                    {query: {i}, update: {$set: {updated: true}}},
                    {query: {i: 100 + i}, update: {$set: {upserted: true}}, upsert: true},
                    {query: {i}, remove: true},
                ];
                const res = findAndModify(coll, cmds[i % cmds.length]);
                assert.eq(res.lastErrorObject.n, 1, "findAndModify result", {res});
            };
            for (let i = 0; i < 10; ++i) {
                update(i);
            }
            assertScheduledRefreshes(queueDepthBefore, 0, "10 of 100 docs written is not past 10%");

            update(10);
            assertScheduledRefreshes(queueDepthBefore, 1, "11 of 100 docs written is past 10%");
        });

        it("schedules a refresh once a TTL index deletes more than 10% of the collection", function () {
            const coll = db.ttl_deleted;
            const aDay = 24 * 60 * 60;
            const queueDepthBefore = runTTLPassAfter(() => {
                setPSAMEEnabled(true);
                const anHourAgo = new Date(Date.now() - 60 * 60 * 1000);
                assert.commandWorked(
                    coll.insertMany(
                        // Inserts 99 documents, 10 of them expired (in epoch)
                        // Inserts also one that would expire one hour ago.
                        [...expiryDates(99, 10), anHourAgo].map((expireAt) => ({expireAt})),
                    ),
                );
                // Create a TTL index that will expire documents after a day.
                assert.commandWorked(coll.createIndex({expireAt: 1}, {expireAfterSeconds: aDay}));
                return psameQueueDepth();
            });
            // The 10 docs with expireAt in epoch are expected to be deleted here.
            assert.eq(coll.countDocuments({}), 90, "docs left after the first TTL pass");
            assertScheduledRefreshes(queueDepthBefore, 0, "10 of 100 docs written is not past 10%");

            runTTLPassAfter(() => {
                // Directly on the shard: a router's collMod writes the state of a DDL coordinator,
                // which would schedule refreshes of its own.
                // TODO SERVER-140384: Run it through the router once PSAME ignores non-user
                // collections.
                assert.commandWorked(
                    cluster.shard.getDB(db.getName()).runCommand({
                        collMod: coll.getName(),
                        index: {keyPattern: {expireAt: 1}, expireAfterSeconds: 0},
                    }),
                );
            });
            // The one document that would have expired an hour ago is expected to be deleted here.
            assert.eq(coll.countDocuments({}), 89, "docs left after the second TTL pass");
            assertScheduledRefreshes(queueDepthBefore, 1, "11 of 100 docs written is past 10%");
        });

        it("schedules a refresh once a clustered collection's TTL deletes more than 10% of it", function () {
            const coll = db.ttl_clustered;
            const queueDepthBefore = runTTLPassAfter(() => {
                setPSAMEEnabled(true);
                assert.commandWorked(
                    db.createCollection(coll.getName(), {
                        clusteredIndex: {key: {_id: 1}, unique: true},
                        expireAfterSeconds: 0,
                    }),
                );
                assert.commandWorked(coll.insertMany(expiryDates(100, 11).map((_id) => ({_id}))));
                return psameQueueDepth();
            });

            assert.eq(coll.countDocuments({}), 89, "docs left after the TTL pass");
            assertScheduledRefreshes(queueDepthBefore, 1, "11 of 100 docs written is past 10%");
        });

        it("forgets the docs written to a dropped collection", function () {
            const coll = db.dropped;
            setPSAMEEnabled(true);
            insertDocs(coll, 100);
            insertDocs(coll, 5);
            runDDLWithPSAMEDisabled(() => {
                assert(coll.drop());
                insertDocs(coll, 100);
            });
            const queueDepthBefore = psameQueueDepth();

            insertDocs(coll, 10);
            assertScheduledRefreshes(
                queueDepthBefore,
                0,
                "10 of 110 docs written is not past 10%, the 5 written before the drop don't count",
            );
            insertDocs(coll, 2);
            assertScheduledRefreshes(queueDepthBefore, 1, "12 of 110 docs written is past 10%");
        });

        it("forgets the docs written to the collections of a dropped database", function () {
            const droppedDB = db.getSiblingDB(jsTestName() + "_dropped");
            const coll = droppedDB.coll;
            setPSAMEEnabled(true);
            insertDocs(coll, 100);
            insertDocs(coll, 5);
            runDDLWithPSAMEDisabled(() => {
                assert.commandWorked(droppedDB.dropDatabase());
                assert.commandWorked(droppedDB.createCollection(coll.getName()));
            });
            const queueDepthBefore = psameQueueDepth();

            insertDocs(coll, 1);
            assertScheduledRefreshes(
                queueDepthBefore,
                1,
                "1 of 1 docs written is past 10%, the 5 written before the dropDatabase don't count",
            );
        });
    });
}
