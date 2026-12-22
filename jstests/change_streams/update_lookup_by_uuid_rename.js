/**
 * Verifies that a change stream with 'fullDocument: "updateLookup"' and
 * 'updateLookupTarget: "uuid"' resolves the post-image lookup from the event's
 * collection UUID against the current catalog, independently of the stream's scope.
 * Update events observed after a collection rename therefore still report the stored
 * document (found under the collection's new name), instead of a spurious
 * fullDocument: null that the client cannot distinguish from a legitimate delete.
 * Without the option the lookup targets the event's namespace and reports null for
 * the same events (the pre-fix behavior).
 *
 * Each stream is opened with a collection namespace so the suite's passthrough can
 * upconvert it to the scope under test (collection, whole-db, or whole-cluster).
 * The update event and its fullDocument are asserted, together with the rename event that
 * follows it; any drop or invalidate events are deliberately ignored.
 *
 * @tags: [
 *   # The exact change-event assertions no longer hold once the txn passthrough bundles
 *   # the test's writes into transactions.
 *   change_stream_does_not_expect_txns,
 * ]
 */
import {
    assertCreateCollection,
    assertDropAndRecreateCollection,
    assertDropCollection,
} from "jstests/libs/collection_drop_recreate.js";
import {withFailPointForAllShardsAndMongos} from "jstests/libs/fail_point_util.js";
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {beforeEach, afterEach, describe} from "jstests/libs/mochalite.js";
import {
    expectedUpdateLookupEngine,
    readUpdateLookupDelta,
    ServerStatusMetrics,
    UpdateLookupExecutor,
} from "jstests/libs/query/change_stream_metrics_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {
    assertGetMoreFailsWithExpectedError,
    itOnMongod,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";

describe("updateLookup by collection UUID across renames", function () {
    const testDB = db.getSiblingDB(jsTestName());
    const otherDB = db.getSiblingDB(jsTestName() + "_other");
    const collNameA = "collA";
    const collNameB = "collB";
    const collNameC = "collC";

    beforeEach(function () {
        assertDropCollection(testDB, collNameB);
        assertDropCollection(testDB, collNameC);
        assertDropCollection(otherDB, collNameA);
        assertDropAndRecreateCollection(testDB, collNameA);
    });

    afterEach(function () {
        assertDropCollection(testDB, collNameA);
        assertDropCollection(testDB, collNameB);
        assertDropCollection(testDB, collNameC);
        assertDropCollection(otherDB, collNameA);
    });

    itOnMongod(testDB, "update event after rename finds the document", function () {
        withChangeStreamTest(testDB, (cst) => {
            const collA = testDB.getCollection(collNameA);
            assert.commandWorked(collA.insert({_id: 42, status: "new"}));
            FixtureHelpers.awaitLastOpCommitted(testDB);
            const cursor = cst.startWatchingChanges({
                pipeline: [
                    {$changeStream: {fullDocument: "updateLookup", updateLookupTarget: "uuid"}},
                ],
                collection: collNameA,
            });

            assert.commandWorked(collA.update({_id: 42}, {$set: {status: "paid"}}));
            assert.commandWorked(collA.renameCollection(collNameB));
            FixtureHelpers.awaitLastOpCommitted(testDB);

            cst.assertNextChangesEqual({
                cursor,
                expectedChanges: [
                    {
                        documentKey: {_id: 42},
                        fullDocument: {_id: 42, status: "paid"},
                        ns: {db: testDB.getName(), coll: collNameA},
                        operationType: "update",
                    },
                    {
                        operationType: "rename",
                        ns: {db: testDB.getName(), coll: collNameA},
                        to: {db: testDB.getName(), coll: collNameB},
                    },
                ],
            });
        });
    });

    itOnMongod(testDB, "aggregation engine finds the document after rename", function () {
        withFailPointForAllShardsAndMongos({
            conn: testDB.getMongo(),
            failPointName: "forceChangeStreamUpdateLookupEngine",
            data: {engine: "aggregation"},
            callback: () => {
                const delta = ServerStatusMetrics.withServerStatusMetricsAcrossCluster(
                    testDB,
                    () => {
                        withChangeStreamTest(testDB, (cst) => {
                            const collA = testDB.getCollection(collNameA);
                            assert.commandWorked(collA.insert({_id: 42, status: "new"}));
                            FixtureHelpers.awaitLastOpCommitted(testDB);
                            const cursor = cst.startWatchingChanges({
                                pipeline: [
                                    {
                                        $changeStream: {
                                            fullDocument: "updateLookup",
                                            updateLookupTarget: "uuid",
                                        },
                                    },
                                ],
                                collection: collNameA,
                            });

                            assert.commandWorked(collA.update({_id: 42}, {$set: {status: "paid"}}));
                            assert.commandWorked(collA.renameCollection(collNameB));
                            FixtureHelpers.awaitLastOpCommitted(testDB);

                            cst.assertNextChangesEqual({
                                cursor,
                                expectedChanges: [
                                    {
                                        documentKey: {_id: 42},
                                        fullDocument: {_id: 42, status: "paid"},
                                        ns: {db: testDB.getName(), coll: collNameA},
                                        operationType: "update",
                                    },
                                    {
                                        operationType: "rename",
                                        ns: {db: testDB.getName(), coll: collNameA},
                                        to: {db: testDB.getName(), coll: collNameB},
                                    },
                                ],
                            });
                        });
                    },
                );
                const metricsByEngine = readUpdateLookupDelta(delta);
                assert.gte(
                    metricsByEngine[UpdateLookupExecutor.kAggregation].found,
                    1,
                    "forced aggregation engine did not resolve the post-image",
                    {metricsByEngine},
                );
            },
        });
    });

    itOnMongod(testDB, "unsupported _id value falls back to aggregation after rename", function () {
        const delta = ServerStatusMetrics.withServerStatusMetricsAcrossCluster(testDB, () => {
            withChangeStreamTest(testDB, (cst) => {
                const collA = testDB.getCollection(collNameA);
                assert.commandWorked(collA.insert({_id: null, status: "new"}));
                FixtureHelpers.awaitLastOpCommitted(testDB);
                const cursor = cst.startWatchingChanges({
                    pipeline: [
                        {
                            $changeStream: {
                                fullDocument: "updateLookup",
                                updateLookupTarget: "uuid",
                            },
                        },
                    ],
                    collection: collNameA,
                });

                assert.commandWorked(collA.update({_id: null}, {$set: {status: "paid"}}));
                assert.commandWorked(collA.renameCollection(collNameB));
                FixtureHelpers.awaitLastOpCommitted(testDB);

                cst.assertNextChangesEqual({
                    cursor,
                    expectedChanges: [
                        {
                            documentKey: {_id: null},
                            fullDocument: {_id: null, status: "paid"},
                            ns: {db: testDB.getName(), coll: collNameA},
                            operationType: "update",
                        },
                        {
                            operationType: "rename",
                            ns: {db: testDB.getName(), coll: collNameA},
                            to: {db: testDB.getName(), coll: collNameB},
                        },
                    ],
                });
            });
        });
        if (expectedUpdateLookupEngine() === UpdateLookupExecutor.kSBE) {
            const metricsByEngine = readUpdateLookupDelta(delta);
            assert.gte(
                metricsByEngine[UpdateLookupExecutor.kAggregation].found,
                1,
                "unsupported _id did not fall back to the aggregation engine",
                {metricsByEngine},
            );
        }
    });

    itOnMongod(testDB, "without the option: update event after rename reports null", function () {
        withChangeStreamTest(testDB, (cst) => {
            const collA = testDB.getCollection(collNameA);
            assert.commandWorked(collA.insert({_id: 42, status: "new"}));
            FixtureHelpers.awaitLastOpCommitted(testDB);
            const cursor = cst.startWatchingChanges({
                pipeline: [{$changeStream: {fullDocument: "updateLookup"}}],
                collection: collNameA,
            });

            assert.commandWorked(collA.update({_id: 42}, {$set: {status: "paid"}}));
            assert.commandWorked(collA.renameCollection(collNameB));
            FixtureHelpers.awaitLastOpCommitted(testDB);

            cst.assertNextChangesEqual({
                cursor,
                expectedChanges: [
                    {
                        documentKey: {_id: 42},
                        fullDocument: null,
                        ns: {db: testDB.getName(), coll: collNameA},
                        operationType: "update",
                    },
                ],
            });
        });
    });

    itOnMongod(testDB, "update event after drop+recreate reports null", function () {
        withChangeStreamTest(testDB, (cst) => {
            const collA = testDB.getCollection(collNameA);
            assert.commandWorked(collA.insert({_id: 42, status: "new"}));
            FixtureHelpers.awaitLastOpCommitted(testDB);
            const cursor = cst.startWatchingChanges({
                pipeline: [
                    {$changeStream: {fullDocument: "updateLookup", updateLookupTarget: "uuid"}},
                ],
                collection: collNameA,
            });

            assert.commandWorked(collA.update({_id: 42}, {$set: {status: "paid"}}));
            assertDropCollection(testDB, collNameA);
            assertCreateCollection(testDB, collNameA);
            assert.commandWorked(
                testDB.getCollection(collNameA).insert({
                    _id: 42,
                    status: "stale-from-new-collection",
                }),
            );
            FixtureHelpers.awaitLastOpCommitted(testDB);

            cst.assertNextChangesEqual({
                cursor,
                expectedChanges: [
                    {
                        documentKey: {_id: 42},
                        fullDocument: null,
                        ns: {db: testDB.getName(), coll: collNameA},
                        operationType: "update",
                    },
                ],
            });
        });
    });

    itOnMongod(testDB, "update event after cross-db rename reports null", function () {
        const collA = testDB.getCollection(collNameA);

        // Cross-database rename requires an unsharded source collection.
        if (FixtureHelpers.isSharded(collA)) {
            jsTest.log.info("Skipping cross-db rename: the source collection is sharded");
            return;
        }

        withChangeStreamTest(testDB, (cst) => {
            assert.commandWorked(collA.insert({_id: 42, status: "new"}));
            FixtureHelpers.awaitLastOpCommitted(testDB);
            const cursor = cst.startWatchingChanges({
                pipeline: [
                    {$changeStream: {fullDocument: "updateLookup", updateLookupTarget: "uuid"}},
                ],
                collection: collNameA,
            });

            assert.commandWorked(collA.update({_id: 42}, {$set: {status: "paid"}}));
            // DBCollection.renameCollection() prefixes the collection's own database, so a
            // cross-database rename has to go through the admin command.
            assert.commandWorked(
                testDB.adminCommand({
                    renameCollection: collA.getFullName(),
                    to: otherDB.getName() + "." + collNameA,
                }),
            );
            FixtureHelpers.awaitLastOpCommitted(testDB);

            cst.assertNextChangesEqual({
                cursor,
                expectedChanges: [
                    {
                        documentKey: {_id: 42},
                        fullDocument: null,
                        ns: {db: testDB.getName(), coll: collNameA},
                        operationType: "update",
                    },
                ],
            });
        });
    });

    itOnMongod(testDB, "the document is still found after a sequence of renames", function () {
        withChangeStreamTest(testDB, (cst) => {
            const collA = testDB.getCollection(collNameA);
            assert.commandWorked(collA.insert({_id: 9, status: "new"}));
            FixtureHelpers.awaitLastOpCommitted(testDB);
            const cursor = cst.startWatchingChanges({
                pipeline: [
                    {$changeStream: {fullDocument: "updateLookup", updateLookupTarget: "uuid"}},
                ],
                collection: collNameA,
            });

            assert.commandWorked(collA.update({_id: 9}, {$set: {status: "paid"}}));
            assert.commandWorked(collA.renameCollection(collNameB));
            assert.commandWorked(testDB.getCollection(collNameB).renameCollection(collNameC));
            FixtureHelpers.awaitLastOpCommitted(testDB);

            cst.assertNextChangesEqual({
                cursor,
                expectedChanges: [
                    {
                        documentKey: {_id: 9},
                        fullDocument: {_id: 9, status: "paid"},
                        ns: {db: testDB.getName(), coll: collNameA},
                        operationType: "update",
                    },
                ],
            });
        });
    });

    describe("configuration and contrast cases", function () {
        itOnMongod(testDB, "rejected when the optimized updateLookup path is off", function () {
            runWithParamsAllNonConfigNodes(
                testDB.getSiblingDB("admin"),
                {featureFlagChangeStreamOptimizedUpdateLookup: false},
                () => {
                    // On a replica set the construction-time check rejects the stream; on a direct
                    // shard the shard pipeline is built at getMore. Either way the legacy executor
                    // cannot honor a UUID-keyed target.
                    const result = testDB.runCommand({
                        aggregate: collNameA,
                        pipeline: [
                            {
                                $changeStream: {
                                    fullDocument: "updateLookup",
                                    updateLookupTarget: "uuid",
                                },
                            },
                        ],
                        cursor: {batchSize: 0},
                    });
                    if (result.ok) {
                        assertGetMoreFailsWithExpectedError({
                            db: testDB,
                            cursorId: result.cursor.id,
                            collName: collNameA,
                            expectedError: (error) => error.code === 13996803,
                            msg: "UUID-keyed stream was not rejected with 13996803 at getMore",
                        });
                    } else {
                        assert.eq(result.code, 13996803, "UUID-keyed stream was not rejected", {
                            result,
                        });
                    }
                },
            );
        });

        for (const [name, options] of [
            ["matchCollectionUUIDForUpdateLookup", {matchCollectionUUIDForUpdateLookup: true}],
            ["namespaceAndUUID", {updateLookupTarget: "namespaceAndUUID"}],
        ]) {
            itOnMongod(testDB, `${name} still reports null after rename`, function () {
                withChangeStreamTest(testDB, (cst) => {
                    const collA = testDB.getCollection(collNameA);
                    assert.commandWorked(collA.insert({_id: 7, status: "new"}));
                    FixtureHelpers.awaitLastOpCommitted(testDB);
                    const cursor = cst.startWatchingChanges({
                        pipeline: [{$changeStream: {fullDocument: "updateLookup", ...options}}],
                        collection: collNameA,
                    });

                    assert.commandWorked(collA.update({_id: 7}, {$set: {status: "paid"}}));
                    assert.commandWorked(collA.renameCollection(collNameB));
                    FixtureHelpers.awaitLastOpCommitted(testDB);

                    cst.assertNextChangesEqual({
                        cursor,
                        expectedChanges: [
                            {
                                documentKey: {_id: 7},
                                fullDocument: null,
                                ns: {db: testDB.getName(), coll: collNameA},
                                operationType: "update",
                            },
                        ],
                    });
                });
            });
        }
    });
});
