/**
 * Smoke tests for v2 collection-level change streams, ignoreRemovedShards mode in a sharded
 * cluster. Also asserts the 'changeStreams.shardTargeting' serverStatus metrics recorded while
 * draining the stream (state-machine entries, the degraded gauge staying balanced, control events,
 * and placement-history lookups).
 *
 * @tags: [
 *   # Whitebox test tied to collection-scope removed-shard bookkeeping; breaks once upconverted.
 *   do_not_run_in_whole_db_passthrough,
 *   do_not_run_in_whole_cluster_passthrough,
 *   # Assume balancer is off, and we do not get random moveChunk events during the test.
 *   assumes_balancer_off,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   requires_fcv_90,
 *   requires_sharding,
 *   uses_change_streams,
 *   # Incompatible with embedded config server, because the config server would be embedded on a
 *   # shard that this test will remove.
 *   config_shard_incompatible,
 *   # The test runs for a long time, so do not run it on very slow build variants.
 *   incompatible_aubsan,
 *   tsan_incompatible,
 *   resource_intensive,
 * ]
 */

import {ReplSetTest} from "jstests/libs/replsettest.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {describe, it, before, after, beforeEach, afterEach} from "jstests/libs/mochalite.js";
import {
    assertCreateCollection,
    assertDropCollection,
} from "jstests/libs/collection_drop_recreate.js";
import {
    ChangeStreamTest,
    assertOpenCursors,
    cursorCommentFilter,
    distributeCollectionDataOverShards,
    getClusterTime,
    waitForClusterTime,
    withBalancerEnabled,
} from "jstests/libs/query/change_stream_util.js";
import {removeShard} from "jstests/sharding/libs/remove_shard_util.js";
import {
    readShardTargetingDelta,
    ServerStatusMetrics,
} from "jstests/libs/query/change_stream_metrics_util.js";

describe("$changeStream v2, ignoreRemovedShards mode", function () {
    let st;
    let db;
    let coll;
    let csTest;
    let extraReplicaSetsToRemove = [];
    let shardsToReAdd = [];

    let skipCheckingIndexesConsistentAcrossClusterWas;

    before(() => {
        // Store the current value of 'skipCheckingIndexesConsistentAcrossCluster' so that we can
        // restore it later.
        skipCheckingIndexesConsistentAcrossClusterWas =
            TestData.skipCheckingIndexesConsistentAcrossCluster;

        // Temporarily turn off this check because it fails when at least one of the shards of the
        // `ShardingTest` Fixture has been removed. It is fine to skip the index consistency in this
        // test because it focuses on change stream results correctness.
        TestData.skipCheckingIndexesConsistentAcrossCluster = true;

        // Create one cluster shared across all test cases. afterEach() restores removed shards via
        // addShard so each test starts with a full 4-shard cluster without a full restart.
        // shard3 is never removed; it ensures the cluster always has at least one shard for a clean
        // shutdown.
        st = new ShardingTest({
            shards: 4,
            mongos: 1,
            config: 1,
            rs: {
                nodes: 1,
                setParameter: {
                    writePeriodicNoops: true,
                    periodicNoopIntervalSecs: 1,
                },
            },
            other: {
                enableBalancer: false,
                // Match the shards' no-op cadence so waitForClusterTime() converges without relying
                // on a config write from a preceding test case.
                configOptions: {
                    setParameter: {
                        writePeriodicNoops: true,
                        periodicNoopIntervalSecs: 1,
                    },
                },
            },
        });
    });

    after(() => {
        st.stop();
        // Restore the previous value of 'skipCheckingIndexesConsistentAcrossCluster' so that the
        // change does not leak into any following tests running in the same instance.
        TestData.skipCheckingIndexesConsistentAcrossCluster =
            skipCheckingIndexesConsistentAcrossClusterWas;
    });

    beforeEach(function () {
        db = st.s.getDB(jsTestName());
        db.dropDatabase();
        coll = db.test;
        extraReplicaSetsToRemove = [];
        shardsToReAdd = [];
    });

    afterEach(function () {
        if (csTest) {
            csTest.cleanUp();
            csTest = null;
        }
        db.dropDatabase();
        withBalancerEnabled(st.s, () => {
            extraReplicaSetsToRemove.forEach((shard) => {
                removeShard(st, shard.shardName);
                shard.stopSet();
            });
            extraReplicaSetsToRemove = [];
        });
        // Re-introduce any decommissioned shards back into the cluster.
        shardsToReAdd.forEach((shard) => {
            assert.commandWorked(
                st.s.adminCommand({
                    addShard: shard.rs.getURL(),
                    name: shard.shardName,
                }),
            );
        });
    });

    // Query the current data distribution of the collection across the shards.
    function getCollDataDistribution() {
        let docs = {};
        [st.shard0, st.shard1, st.shard2, st.shard3].forEach((shardConn) => {
            docs[shardConn.shardName] = shardConn
                .getDB(db.getName())
                [coll.getName()].find()
                .itcount();
        });
        extraReplicaSetsToRemove.forEach((shard) => {
            docs[shard.shardName] = shard
                .getPrimary()
                .getDB(db.getName())
                [coll.getName()].find()
                .itcount();
        });
        return docs;
    }

    // Asserts that the collection data distribution matches the expected counts per shard.
    function assertCollDataDistribution(expectedCounts) {
        assert.soon(
            () => {
                const actual = getCollDataDistribution();
                return Object.keys(expectedCounts).every((shardName) => {
                    return actual[shardName] == expectedCounts[shardName];
                });
            },
            () => {
                return (
                    "Data distribution did not match expected counts. Current distribution: " +
                    tojsononeline(getCollDataDistribution()) +
                    ", expected: " +
                    tojsononeline(expectedCounts)
                );
            },
        );
    }

    // Builds an expected change event for an insert operation. The document key used is identical
    // to 'doc', unless the document key is explicitly specified in 'documentKey'.
    function buildExpectedInsertEvent(shard, doc, documentKey = undefined) {
        return {
            documentKey: documentKey ?? doc,
            fullDocument: Object.assign({}, doc, {shardId: shard.shardName}),
            ns: {db: db.getName(), coll: coll.getName()},
            operationType: "insert",
        };
    }

    // Builds an expected change event for the specified operation type plus the namespace of the
    // underlying collection.
    function buildExpectedEventForNamespace(operationType) {
        return {
            ns: {db: db.getName(), coll: coll.getName()},
            operationType,
        };
    }

    // Builds an expected change event for the specified operation type, without a namespace.
    function buildExpectedEventWithoutNamespace(operationType) {
        return {
            operationType,
        };
    }

    // Insert a document into the collection and verify that it was inserted on the expected shard.
    function insertDocumentOnShard(doc, shard) {
        let counts = getCollDataDistribution();
        doc.shardId = shard.shardName;
        assert.commandWorked(coll.insert(doc));
        counts[shard.shardName] += 1;
        assertCollDataDistribution(counts);
    }

    // Execute a series of operations on the collection, then decommission the specified shards.
    function executeCollectionOperations(shardsToDecommission, beforeDecommission, dropCollection) {
        // Create and shard a collection and allocate collection to shard set {shard0, shard1}.
        assertCreateCollection(db, coll.getName());
        assert.commandWorked(db.adminCommand({shardCollection: coll.getFullName(), key: {_id: 1}}));

        // Enable the balancer for the following operations, as it is needed for certain operations
        // that need move data between the shards, such as the 'removeShard' command.
        // The test will hang forever if the balancer is not enabled.
        withBalancerEnabled(st.s, () => {
            distributeCollectionDataOverShards(db, coll, {
                middle: {_id: 0},
                chunks: [
                    {find: {_id: -1}, to: st.shard0.shardName},
                    {find: {_id: 1}, to: st.shard1.shardName},
                ],
            });

            // Initially there should be 0 documents present.
            assertCollDataDistribution({
                [st.shard0.shardName]: 0,
                [st.shard1.shardName]: 0,
                [st.shard2.shardName]: 0,
            });

            jsTest.log.info("Inserting initial documents on {shard0, shard1}");

            // Insert documents into the collection so the documents are distributed to {shard0, shard1}.
            insertDocumentOnShard({_id: -1, a: -1}, st.shard0);
            insertDocumentOnShard({_id: 1, a: 1}, st.shard1);
            insertDocumentOnShard({_id: -3, a: -3}, st.shard0);

            assertCollDataDistribution({
                [st.shard0.shardName]: 2,
                [st.shard1.shardName]: 1,
                [st.shard2.shardName]: 0,
            });

            // Reshard collection and allocate to shards {shard1, shard2}. This also changes the
            // returned document keys for the events to include the new shard key field.
            jsTest.log.info("Resharding collection to {shard1, shard2}");
            assert.commandWorked(
                st.s.adminCommand({
                    reshardCollection: coll.getFullName(),
                    key: {a: 1},
                    numInitialChunks: 1,
                }),
            );
            distributeCollectionDataOverShards(db, coll, {
                middle: {a: 0},
                chunks: [
                    {find: {a: -1}, to: st.shard1.shardName},
                    {find: {a: 1}, to: st.shard2.shardName},
                ],
            });
            assertCollDataDistribution({
                [st.shard0.shardName]: 0,
                [st.shard1.shardName]: 2,
                [st.shard2.shardName]: 1,
            });

            // Insert some documents into the collection, targeting the different shards.
            jsTest.log.info("Inserting more documents to {shard1, shard2}");
            insertDocumentOnShard({_id: 3, a: -1}, st.shard1);
            insertDocumentOnShard({_id: 2, a: 2}, st.shard2);
            insertDocumentOnShard({_id: 4, a: 1}, st.shard2);
            insertDocumentOnShard({_id: -2, a: -2}, st.shard1);

            assertCollDataDistribution({
                [st.shard0.shardName]: 0,
                [st.shard1.shardName]: 4,
                [st.shard2.shardName]: 3,
            });

            // Before decommissioning any shards, move the associated collections and databases away
            // from the shard to decommission, using the balancer.
            beforeDecommission();
            shardsToReAdd.push(...shardsToDecommission);
            shardsToDecommission.forEach((shardToDecommission) => {
                // Remove and decommission a shard from the system.
                jsTest.log.info(`Decommissioning shard ${shardToDecommission.shardName}`);
                removeShard(st, shardToDecommission.shardName);
                st.restartShardClean(shardToDecommission);
                jsTest.log.info(
                    `Shard ${shardToDecommission.shardName} successfully decommissioned`,
                );
            });
        });

        if (shardsToDecommission.length > 0) {
            jsTest.log.info(`Successfully decommissioned the requested shards`);
        }

        if (dropCollection) {
            // Drop collection.
            assertDropCollection(db, coll.getName());
        }
    }

    it("returns events in ignoreRemovedShards mode after shard has been removed", () => {
        // Enable sharding on the the test database and ensure that the primary is shard0.
        assert.commandWorked(
            db.adminCommand({
                enableSharding: db.getName(),
                primaryShard: st.shard0.shardName,
            }),
        );

        // Record high-watermark time marking the start point of the test.
        const startAtOperationTime = getClusterTime(db);

        // Execute the operations on the collection, make shard2 the primary shard for the database
        // and then remove shard0.
        executeCollectionOperations(
            [st.shard0],
            () => {
                assert.commandWorked(
                    st.s.adminCommand({
                        movePrimary: coll.getDB().getName(),
                        to: st.shard2.shardName,
                    }),
                );
            },
            true,
        );

        // Open a change stream and compare the events. The metrics window spans cursor
        // establishment through the drain: the topology-handler stage enters degraded mode while
        // establishing the first bounded segment over the removed shard (the cursor is opened with
        // a default batchSize, so the pipeline runs before the first batch returns) and exits it
        // during the drain, so the degraded gauge must end balanced at its starting value.
        const drainDelta = ServerStatusMetrics.withServerStatusMetrics(db, () => {
            csTest = new ChangeStreamTest(db);
            const csCursor = csTest.startWatchingChanges({
                pipeline: [
                    {
                        $changeStream: {
                            version: "v2",
                            ignoreRemovedShards: true,
                            startAtOperationTime,
                        },
                    },
                ],
                collection: coll,
            });

            // Read events until invalidation. We only expect to see events from shard1 and shard2.
            csTest.assertNextChangesEqual({
                cursor: csCursor,
                expectedChanges: [
                    buildExpectedInsertEvent(st.shard1, {_id: 1, a: 1}, {_id: 1}),
                    buildExpectedInsertEvent(st.shard1, {_id: 3, a: -1}),
                    buildExpectedInsertEvent(st.shard2, {_id: 2, a: 2}),
                    buildExpectedInsertEvent(st.shard2, {_id: 4, a: 1}),
                    buildExpectedInsertEvent(st.shard1, {_id: -2, a: -2}),
                    buildExpectedEventForNamespace("drop"),
                    buildExpectedEventWithoutNamespace("invalidate"),
                ],
            });

            csTest.assertNoChange(csCursor);
        });
        const drainMetrics = readShardTargetingDelta(drainDelta);
        assert.gte(drainMetrics.topologyState.fetchingDegradedGettingChangeEvent, 1, {
            drainMetrics,
        });
        assert.gte(drainMetrics.topologyState.fetchingNormalGettingChangeEvent, 1, {drainMetrics});
        assert.eq(drainMetrics.topologyState.final, 1, {drainMetrics});
        // Degraded mode was entered and exited within the window: the gauge must be balanced.
        assert.eq(drainMetrics.degraded, 0, {drainMetrics});
        assert.gte(drainMetrics.placementHistoryLookup.ok, 1, {drainMetrics});
    });

    it("returns events in ignoreRemovedShards mode after multiple shards have been removed", () => {
        // Enable sharding on the the test database and ensure that the primary is shard0.
        assert.commandWorked(
            db.adminCommand({
                enableSharding: db.getName(),
                primaryShard: st.shard0.shardName,
            }),
        );

        // Record high-watermark time marking the start point of the test.
        const startAtOperationTime = getClusterTime(db);

        // Execute the operations on the collection, make shard2 the primary shard for the database
        // and then remove shard0 and shard1.
        executeCollectionOperations(
            [st.shard0, st.shard1],
            () => {
                assert.commandWorked(
                    st.s.adminCommand({
                        movePrimary: coll.getDB().getName(),
                        to: st.shard2.shardName,
                    }),
                );
            },
            true,
        );

        // Open a change stream and compare the events, wrapped as in the previous test: the
        // topology-handler stage enters degraded mode establishing the bounded segment over the
        // removed shards and exits it during the drain, so the degraded gauge ends balanced.
        const drainDelta = ServerStatusMetrics.withServerStatusMetrics(db, () => {
            csTest = new ChangeStreamTest(db);
            const csCursor = csTest.startWatchingChanges({
                pipeline: [
                    {
                        $changeStream: {
                            version: "v2",
                            ignoreRemovedShards: true,
                            startAtOperationTime,
                        },
                    },
                ],
                collection: coll,
            });

            // Read events until invalidation. We only expect to see events from shard2.
            csTest.assertNextChangesEqual({
                cursor: csCursor,
                expectedChanges: [
                    buildExpectedInsertEvent(st.shard2, {_id: 2, a: 2}),
                    buildExpectedInsertEvent(st.shard2, {_id: 4, a: 1}),
                    buildExpectedEventForNamespace("drop"),
                    buildExpectedEventWithoutNamespace("invalidate"),
                ],
            });

            csTest.assertNoChange(csCursor);
        });
        const drainMetrics = readShardTargetingDelta(drainDelta);
        assert.gte(drainMetrics.topologyState.fetchingDegradedGettingChangeEvent, 1, {
            drainMetrics,
        });
        assert.gte(drainMetrics.topologyState.fetchingNormalGettingChangeEvent, 1, {drainMetrics});
        assert.eq(drainMetrics.topologyState.final, 1, {drainMetrics});
        assert.eq(drainMetrics.degraded, 0, {drainMetrics});
        assert.gte(drainMetrics.placementHistoryLookup.ok, 1, {drainMetrics});
    });

    it("returns events in ignoreRemovedShards mode after shard has been removed, showExpandedEvents", () => {
        // Enable sharding on the the test database and ensure that the primary is shard0.
        assert.commandWorked(
            db.adminCommand({
                enableSharding: db.getName(),
                primaryShard: st.shard0.shardName,
            }),
        );

        // Record high-watermark time marking the start point of the test.
        const startAtOperationTime = getClusterTime(db);

        // Execute the operations on the collection and then remove shard2.
        executeCollectionOperations([st.shard2], () => {}, true);

        // Open a change stream and compare the events, wrapped as in the first test: entering and
        // exiting degraded mode across the drain leaves the gauge balanced.
        const drainDelta = ServerStatusMetrics.withServerStatusMetrics(db, () => {
            csTest = new ChangeStreamTest(db);
            const csCursor = csTest.startWatchingChanges({
                pipeline: [
                    {
                        $changeStream: {
                            version: "v2",
                            ignoreRemovedShards: true,
                            showExpandedEvents: true,
                            startAtOperationTime,
                        },
                    },
                ],
                collection: coll,
            });

            // Read events until invalidation. We only expect to see events from shard0 and shard1.
            csTest.assertNextChangesEqual({
                cursor: csCursor,
                expectedChanges: [
                    buildExpectedEventForNamespace("create"),
                    buildExpectedEventForNamespace("shardCollection"),
                    buildExpectedInsertEvent(st.shard0, {_id: -1, a: -1}, {_id: -1}),
                    buildExpectedInsertEvent(st.shard1, {_id: 1, a: 1}, {_id: 1}),
                    buildExpectedInsertEvent(st.shard0, {_id: -3, a: -3}, {_id: -3}),
                    buildExpectedEventForNamespace("reshardCollection"),
                    buildExpectedInsertEvent(st.shard1, {_id: 3, a: -1}),
                    buildExpectedInsertEvent(st.shard1, {_id: -2, a: -2}),
                    buildExpectedEventForNamespace("drop"),
                    buildExpectedEventWithoutNamespace("invalidate"),
                ],
            });

            csTest.assertNoChange(csCursor);
        });
        const drainMetrics = readShardTargetingDelta(drainDelta);
        assert.gte(drainMetrics.topologyState.fetchingDegradedGettingChangeEvent, 1, {
            drainMetrics,
        });
        assert.gte(drainMetrics.topologyState.fetchingNormalGettingChangeEvent, 1, {drainMetrics});
        assert.eq(drainMetrics.topologyState.final, 1, {drainMetrics});
        assert.eq(drainMetrics.degraded, 0, {drainMetrics});
        assert.gte(drainMetrics.placementHistoryLookup.ok, 1, {drainMetrics});
    });

    it("returns only new events in ignoreRemovedShards mode after all original shards were decommissioned", () => {
        // Enable sharding on the the test database and ensure that the primary is shard0.
        assert.commandWorked(
            db.adminCommand({
                enableSharding: db.getName(),
                primaryShard: st.shard0.shardName,
            }),
        );

        // Record high-watermark time marking the start point of the test.
        const startAtOperationTime = getClusterTime(db);

        let newShard = null;

        // Execute the operations on the collection, add a new shard and make this new shard the
        // primary shard for the database. Then decommission shard0, shard1 and shard2.
        executeCollectionOperations(
            [st.shard0, st.shard1, st.shard2],
            () => {
                newShard = new ReplSetTest({
                    nodes: 1,
                    setParameter: {
                        writePeriodicNoops: true,
                        periodicNoopIntervalSecs: 1,
                    },
                });

                newShard.startSet({shardsvr: ""});
                newShard.initiate();

                let res = assert.commandWorked(
                    st.s.adminCommand({
                        addShard: newShard.getURL(),
                        name: newShard.name,
                    }),
                );
                newShard.shardName = res.shardAdded;

                jsTest.log.info(`Added new shard: ${newShard.shardName}`);

                // Make the new shard the primary for the database. No change stream is open yet at
                // this point, so this is not observed by any targeter and does not increment the
                // movePrimary control-event counter.
                assert.commandWorked(
                    st.s.adminCommand({
                        movePrimary: coll.getDB().getName(),
                        to: newShard.shardName,
                    }),
                );

                // Make the new shard responsible for all chunks, including any newly inserted
                // documents.
                distributeCollectionDataOverShards(db, coll, {
                    middle: {a: 0},
                    chunks: [
                        {find: {a: -100}, to: st.shard3.shardName},
                        {find: {a: 0}, to: newShard.shardName},
                    ],
                });
            },
            false,
        );

        assert.neq(newShard, null, "Expected a new shard to have been added");
        extraReplicaSetsToRemove.push(newShard);

        // Open a change stream and compare the events.
        let csCursor;
        const openDelta = ServerStatusMetrics.withServerStatusMetrics(db, () => {
            csTest = new ChangeStreamTest(db);
            csCursor = csTest.startWatchingChanges({
                pipeline: [
                    {
                        $changeStream: {
                            version: "v2",
                            ignoreRemovedShards: true,
                            startAtOperationTime,
                        },
                    },
                ],
                collection: coll,
            });

            // There should be no events returned since all original shards have been decommissioned.
            csTest.assertNoChange(csCursor);
        });
        const openMetrics = readShardTargetingDelta(openDelta);
        assert.gte(openMetrics.placementHistoryLookup.ok, 1, {openMetrics});

        // Insert a few documents on the just-added shard.
        insertDocumentOnShard({_id: 6, a: 6}, newShard);
        insertDocumentOnShard({_id: 7, a: 7}, newShard);
        assertDropCollection(db, coll.getName());

        // Read the newly inserted documents from the just-added shard.
        csTest.assertNextChangesEqual({
            cursor: csCursor,
            expectedChanges: [
                buildExpectedInsertEvent(newShard, {_id: 6, a: 6}),
                buildExpectedInsertEvent(newShard, {_id: 7, a: 7}),
                buildExpectedEventForNamespace("drop"),
                buildExpectedEventWithoutNamespace("invalidate"),
            ],
        });

        csTest.assertNoChange(csCursor);
    });

    it("does not observe invalidate event when collection was dropped before its shard was removed", () => {
        // Enable sharding on the test database with shard0 as primary.
        assert.commandWorked(
            db.adminCommand({
                enableSharding: db.getName(),
                primaryShard: st.shard0.shardName,
            }),
        );

        // Record high-watermark time marking the start point of the test.
        const startAtOperationTime = getClusterTime(db);

        // Create an unsplittable collection; it lives only on shard0 (the primary shard).
        assertCreateCollection(db, coll.getName());

        // Insert documents that land on shard0.
        insertDocumentOnShard({_id: 0, a: 0}, st.shard0);
        insertDocumentOnShard({_id: 1, a: 1}, st.shard0);

        // Drop the collection. The drop event is recorded only on shard0's oplog.
        assertDropCollection(db, coll.getName());

        // Move the database primary to shard3 to allow removing shard0, then remove shard0. After
        // removal, shard0's oplog (including all events above) is no longer accessible. No change
        // stream is open yet at this point, so this movePrimary is not observed by any targeter and
        // does not increment the movePrimary control-event counter.
        withBalancerEnabled(st.s, () => {
            assert.commandWorked(
                st.s.adminCommand({
                    movePrimary: db.getName(),
                    to: st.shard3.shardName,
                }),
            );

            shardsToReAdd.push(st.shard0);
            removeShard(st, st.shard0.shardName);
            st.restartShardClean(st.shard0);
        });

        // Open a retroactive collection-level change stream on the dropped collection.
        const comment = "only_shard_removed";
        csTest = new ChangeStreamTest(db);
        let csCursor;
        const openDelta = ServerStatusMetrics.withServerStatusMetrics(db, () => {
            csCursor = csTest.startWatchingChanges({
                pipeline: [
                    {
                        $changeStream: {
                            version: "v2",
                            ignoreRemovedShards: true,
                            startAtOperationTime,
                        },
                    },
                ],
                collection: coll,
                aggregateOptions: {comment, cursor: {batchSize: 0}},
            });

            // No events should be observed. All events (inserts, drop) occurred on shard0, which has
            // been removed. Since the drop event is not visible, no invalidate event is synthesized.
            csTest.assertNoChange(csCursor);
        });
        assert.gte(readShardTargetingDelta(openDelta).placementHistoryLookup.ok, 1, {openDelta});

        // The collection is not present, so we expect only its primary shard to be tracked.
        assertOpenCursors(
            st,
            [st.shard3.shardName],
            /*expectedConfigCursor=*/ false,
            cursorCommentFilter(comment),
        );

        // Recreate the collection.
        assertCreateCollection(db, coll.getName());

        // Make sure collection is placed on shard2.
        assert.commandWorked(
            st.s.adminCommand({
                moveCollection: coll.getFullName(),
                toShard: st.shard2.shardName,
            }),
        );

        insertDocumentOnShard({_id: 2, a: 2}, st.shard2);
        csTest.assertNextChangesEqual({
            cursor: csCursor,
            expectedChanges: [buildExpectedInsertEvent(st.shard2, {_id: 2, a: 2}, {_id: 2})],
        });

        csTest.assertNoChange(csCursor);

        assertOpenCursors(
            st,
            [st.shard2.shardName],
            /*expectedConfigCursor=*/ false,
            cursorCommentFilter(comment),
        );
    });

    it("does not observe invalidate event when collection was dropped before its last shard was removed", () => {
        // Enable sharding on the test database with shard0 as primary.
        assert.commandWorked(
            db.adminCommand({
                enableSharding: db.getName(),
                primaryShard: st.shard0.shardName,
            }),
        );

        // Record high-watermark time marking the start point of the test.
        const startAtOperationTime = getClusterTime(db);

        // Create an unsharded collection; it lives only on shard0 (the primary shard).
        assertCreateCollection(db, coll.getName());

        // Insert documents that land on shard0.
        insertDocumentOnShard({_id: 0, a: 0}, st.shard0);
        insertDocumentOnShard({_id: 1, a: 1}, st.shard0);

        // Move collection from shard0 to shard1.
        assert.commandWorked(
            st.s.adminCommand({
                moveCollection: coll.getFullName(),
                toShard: st.shard1.shardName,
            }),
        );

        insertDocumentOnShard({_id: 2, a: 2}, st.shard1);

        // Drop the collection. The drop event is recorded only on shard1's oplog.
        coll.drop();

        // Remove shard1 from the cluster. After removal, shard1's oplog (including the drop event)
        // is no longer accessible.
        withBalancerEnabled(st.s, () => {
            shardsToReAdd.push(st.shard1);
            removeShard(st, st.shard1.shardName);
            st.restartShardClean(st.shard1);
        });

        // Open a retroactive change stream on the dropped collection.
        const comment = "last_shard_removed";
        csTest = new ChangeStreamTest(db);
        let csCursor;
        const openDelta = ServerStatusMetrics.withServerStatusMetrics(db, () => {
            csCursor = csTest.startWatchingChanges({
                pipeline: [
                    {
                        $changeStream: {
                            version: "v2",
                            ignoreRemovedShards: true,
                            startAtOperationTime,
                        },
                    },
                ],
                collection: coll.getName(),
                aggregateOptions: {comment, cursor: {batchSize: 0}},
            });

            csTest.assertNextChangesEqual({
                cursor: csCursor,
                expectedChanges: [
                    buildExpectedInsertEvent(st.shard0, {_id: 0, a: 0}, {_id: 0}),
                    buildExpectedInsertEvent(st.shard0, {_id: 1, a: 1}, {_id: 1}),
                ],
            });

            csTest.assertNoChange(csCursor);
        });
        assert.gte(readShardTargetingDelta(openDelta).placementHistoryLookup.ok, 1, {openDelta});

        assertOpenCursors(
            st,
            [st.shard0.shardName],
            /*expectedConfigCursor=*/ false,
            cursorCommentFilter(comment),
        );
    });

    it("does not return events in ignoreRemovedShards mode for a non-existing collection", () => {
        // Pick a start point the config server can serve historical placement for, so the v2
        // topology handler installs the db-absent targeter instead of parking in 'waiting'. Waiting
        // for the config server to catch up also keeps this case independent of the others' order.
        const startAtOperationTime = waitForClusterTime(db, st);

        // Open a change stream on a non-existing collection in ignoreRemovedShards mode from the
        // original start point, and assume that there are no events. The never-existing
        // collection's database installs the db-absent targeter state.
        const comment = "non_existing_collection";
        csTest = new ChangeStreamTest(db);
        let csCursor;
        const openDelta = ServerStatusMetrics.withServerStatusMetrics(db, () => {
            csCursor = csTest.startWatchingChanges({
                pipeline: [
                    {
                        $changeStream: {
                            version: "v2",
                            ignoreRemovedShards: true,
                            startAtOperationTime,
                        },
                    },
                ],
                collection: coll.getName(),
                aggregateOptions: {comment, cursor: {batchSize: 0}},
            });

            csTest.assertNoChange(csCursor);
        });
        const openMetrics = readShardTargetingDelta(openDelta);
        assert.eq(openMetrics.targeterScope.collection.dbAbsent, 1, {openMetrics});
        assert.gte(openMetrics.placementHistoryLookup.ok, 1, {openMetrics});

        assertOpenCursors(st, [], /*expectedConfigCursor=*/ true, cursorCommentFilter(comment));
    });
});
