/**
 * Tests that the change stream with 'fullDocument: updateLookup' option performs the lookup only by
 * nss by default and does an additional collection UUID check when
 * 'matchCollectionUUIDForUpdateLookup: true' or 'updateLookupTarget: "namespaceAndUUID"' is set.
 * The 'updateLookupTarget: "uuid"' row instead follows the event's collection UUID within the
 * event's database, so it still finds the document after a within-db rename but reports a null
 * fullDocument after a cross-db rename, drop, dropDatabase, or reshard. Also covers the collection-
 * and database-gone cases (dropCollection, dropDatabase), which must report a null fullDocument.
 *
 * The failpoint-orchestrated mid-batch DDL and interrupt cases live in
 * jstests/noPassthrough/query/change_stream_update_lookup_midbatch.js: their parallel-shell
 * getMores and exact batch counts do not survive passthrough overrides.
 *
 * @tags: [
 *   featureFlagChangeStreamOptimizedUpdateLookup,
 *   # The exact change-event and metrics-delta assertions no longer hold once the txn
 *   # passthrough bundles the test's writes into transactions.
 *   change_stream_does_not_expect_txns,
 *   requires_fcv_90,
 * ]
 */
import {
    assertCreateCollection,
    assertDropCollection,
    assertDropAndRecreateCollection,
} from "jstests/libs/collection_drop_recreate.js";
import {isClusterNode} from "jstests/concurrency/fsm_workload_helpers/server_types.js";
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {beforeEach, afterEach, describe, it} from "jstests/libs/mochalite.js";
import {itNotInMultiversion, withChangeStreamTest} from "jstests/libs/query/change_stream_util.js";
import {
    expectedUpdateLookupEngine,
    readUpdateLookupDelta,
    ServerStatusMetrics,
} from "jstests/libs/query/change_stream_metrics_util.js";

describe("change stream", function () {
    const testDB = db.getSiblingDB(jsTestName());
    const otherDB = db.getSiblingDB(jsTestName() + "_other");
    const collNameA = "collA";
    const collNameB = "collB";

    // The single source of truth for which DDL ops this test covers. Each entry names the op, says
    // whether it needs a sharded cluster (requiresSharding) plus four facts the driver needs to
    // compute the expected outcome:
    //   - changesUuid: does the op give collA a different UUID than before? (a collection that no
    //     longer exists also counts: there is trivially no UUID left for anything to match).
    //   - uuidKeyedLookupFindsDoc: will the UUID-keyed lookup still resolve the event's collection
    //     within the event's database after 'run'? (a within-db rename and sharding keep it;
    //     drop/dropDatabase/reshard and a cross-db rename do not).
    //   - collectionExists: is there a collection at collA once 'run' returns?
    //   - shouldRecreateCollection: did 'run' make the old collA go away outright (rename-away,
    //     drop), requiring it to be recreated and insert a replacement document?
    const ddlOps = [
        {
            name: "renameCollectionWithinDb",
            requiresSharding: false,
            changesUuid: true,
            // The collection keeps its UUID and stays in the stream's database, now under
            // collNameB, so the UUID-keyed lookup still finds the document.
            uuidKeyedLookupFindsDoc: true,
            collectionExists: true,
            shouldRecreateCollection: true,
            canRun: () => true,
            run: () =>
                assert.commandWorked(testDB.getCollection(collNameA).renameCollection(collNameB)),
        },
        {
            name: "renameCollectionCrossDb",
            requiresSharding: false,
            changesUuid: true,
            // Renaming across databases gives the target collection a new UUID, so no collection
            // with the event's UUID is left to resolve.
            uuidKeyedLookupFindsDoc: false,
            collectionExists: true,
            shouldRecreateCollection: true,
            // Cross-database rename requires an unsharded source collection and co-located
            // primary shards for the two databases, which sharded passthroughs do not guarantee.
            // The UUID-keyed sharded case is covered by the dedicated sharding test.
            canRun: () =>
                !FixtureHelpers.isSharded(testDB.getCollection(collNameA)) &&
                !FixtureHelpers.isMongos(testDB) &&
                !isClusterNode(testDB),
            run: () =>
                assert.commandWorked(
                    testDB.adminCommand({
                        renameCollection: testDB.getCollection(collNameA).getFullName(),
                        to: otherDB.getCollection(collNameB).getFullName(),
                    }),
                ),
        },
        {
            name: "dropCollection",
            requiresSharding: false,
            changesUuid: true, // no collection remains, so trivially no UUID can match.
            uuidKeyedLookupFindsDoc: false,
            // Left absent (unlike the rename cases, which recreate collA under a new UUID): this
            // exercises the collection-acquisition NamespaceNotFound mapping specifically, as
            // distinct from dropDatabase's routing-layer NamespaceNotFound.
            collectionExists: false,
            shouldRecreateCollection: false,
            canRun: () => true,
            run: () => assertDropCollection(testDB, collNameA),
        },
        {
            name: "dropDatabase",
            requiresSharding: false,
            changesUuid: true, // no database remains, so trivially no UUID can match.
            uuidKeyedLookupFindsDoc: false,
            collectionExists: false,
            shouldRecreateCollection: false,
            canRun: () => true,
            run: () => assert.commandWorked(testDB.dropDatabase()),
        },
        {
            name: "shardCollection",
            requiresSharding: true,
            // Sharding the unsharded collection does not change its UUID. UUID-keyed coverage for
            // this DDL lives in the dedicated sharding test.
            changesUuid: false,
            collectionExists: true,
            shouldRecreateCollection: false,
            canRun: () => !FixtureHelpers.isSharded(testDB.getCollection(collNameA)),
            run: () =>
                assert.commandWorked(
                    testDB.adminCommand({
                        shardCollection: testDB.getCollection(collNameA).getFullName(),
                        key: {_id: 1},
                        numInitialChunks: 2,
                    }),
                ),
        },
        {
            name: "reshardCollection",
            requiresSharding: true,
            // Resharding generates a new collection with the same name but a different UUID.
            // UUID-keyed coverage for this DDL lives in the dedicated sharding test.
            changesUuid: true,
            collectionExists: true,
            shouldRecreateCollection: false,
            canRun: () => FixtureHelpers.isSharded(testDB.getCollection(collNameA)),
            run: () =>
                assert.commandWorked(
                    testDB.adminCommand({
                        reshardCollection: testDB.getCollection(collNameA).getFullName(),
                        key: {_id: 1},
                        numInitialChunks: 2,
                    }),
                ),
        },
    ];

    // Which DDL ops can run depends on the fixture, so this is computed inside each test rather
    // than at describe registration time.
    const configsFor = () =>
        ddlOps
            .filter((op) => !op.requiresSharding || FixtureHelpers.isMongos(testDB))
            .flatMap((op) => {
                const opts = [
                    {},
                    {matchCollectionUUIDForUpdateLookup: false},
                    {matchCollectionUUIDForUpdateLookup: true},
                    {updateLookupTarget: "namespace"},
                    {updateLookupTarget: "namespaceAndUUID"},
                    {updateLookupTarget: "uuid"},
                ];
                return opts.map((changeStreamOptions) => ({
                    op,
                    changeStreamOptions,
                    // Only the explicit updateLookupTarget values are absent from older binaries.
                    requiresLatest: changeStreamOptions.updateLookupTarget !== undefined,
                }));
            });

    const otherDbDummyColl = "dummy";

    beforeEach(function () {
        assertDropCollection(otherDB, collNameB);
        assertDropCollection(otherDB, otherDbDummyColl);
        assertCreateCollection(otherDB, otherDbDummyColl);
        assertDropAndRecreateCollection(testDB, collNameA);
    });

    afterEach(function () {
        assertDropCollection(testDB, collNameA);
        assertDropCollection(testDB, collNameB);
        assertDropCollection(otherDB, collNameB);
        assertDropCollection(otherDB, otherDbDummyColl);
    });

    for (const config of configsFor()) {
        const registerCase = config.requiresLatest ? itNotInMultiversion : it;
        registerCase(`running ${config.op.name} before updateLookup`, function () {
            const {op, changeStreamOptions} = config;
            jsTest.log.info("Running change stream with update lookup test after DDL", {
                op: op.name,
                changeStreamOptions,
            });

            // A UUID-keyed stream is restricted to mongod, so skip only that row under the suite's
            // mongos passthroughs and keep the rest of the matrix covered there.
            if (
                changeStreamOptions.updateLookupTarget === "uuid" &&
                FixtureHelpers.isMongos(testDB)
            ) {
                jsTest.log.info("Skipping UUID-keyed row against mongos", {op: op.name});
                return;
            }

            withChangeStreamTest(testDB, (cst) => {
                let cursor = cst.startWatchingChanges({
                    pipeline: [
                        {$changeStream: {...changeStreamOptions, fullDocument: "updateLookup"}},
                    ],
                    collection: collNameA,
                });

                // Insert 'doc' into 'collA' and ensure it is seen in the change stream.
                const doc = {_id: 0, a: 1};
                assert.commandWorked(testDB.getCollection(collNameA).insert(doc));
                let expected = {
                    documentKey: {_id: doc._id},
                    fullDocument: doc,
                    ns: {db: testDB.getName(), coll: collNameA},
                    operationType: "insert",
                };
                cst.assertNextChangesEqual({cursor: cursor, expectedChanges: [expected]});

                // Update the 'doc' in order to generate the update event.
                assert.commandWorked(
                    testDB.getCollection(collNameA).update({_id: doc._id}, {$inc: {a: 1}}),
                );
                const updatedDocInCollA = {...doc, a: 2};

                if (!op.canRun()) {
                    jsTest.log.info("Test case is not compatible in this suite; early exit", {
                        op: op.name,
                    });
                    return;
                }

                // Only inserted (and only relevant to the expected fullDocument below) when
                // 'op.shouldRecreateCollection' is set.
                const newDocInNewCollA = {
                    ...doc,
                    b: "extra field in the new document in the new collection",
                };

                let expectedFullDocument;
                const delta = ServerStatusMetrics.withServerStatusMetricsAcrossCluster(
                    testDB,
                    () => {
                        op.run();
                        if (op.shouldRecreateCollection) {
                            assertCreateCollection(testDB, collNameA);
                            assert.commandWorked(
                                testDB.getCollection(collNameA).insert(newDocInNewCollA),
                            );
                        }

                        // If this test is running with secondary read preference, it's necessary for the
                        // update to propagate to all secondary nodes and be available for majority reads
                        // before we can assume looking up the document will succeed.
                        FixtureHelpers.awaitLastOpCommitted(testDB);

                        // The document currently sitting at collA's namespace, regardless of
                        // whether updateLookup can actually see it (below).
                        const currentDoc = op.shouldRecreateCollection
                            ? newDocInNewCollA
                            : updatedDocInCollA;

                        if (changeStreamOptions.updateLookupTarget === "uuid") {
                            // UUID-keyed lookup: the document is found iff the collection that
                            // produced the event is still under the event's UUID in the event's
                            // database (a within-db rename keeps it; a cross-db rename does not).
                            expectedFullDocument = op.uuidKeyedLookupFindsDoc
                                ? updatedDocInCollA
                                : null;
                        } else {
                            // Name-keyed lookup (the default, the deprecated
                            // 'matchCollectionUUIDForUpdateLookup' flag, and its
                            // 'updateLookupTarget: "namespaceAndUUID"' replacement): updateLookup
                            // can't see it when there's no collection left to look up, or when the
                            // stream demands an exact UUID match and the op just changed it.
                            // Note: for the rename cases this still finds the replacement
                            // collection's document at the event's (recreated) namespace — the
                            // name-based behavior this feature does not change.
                            const requiresUuidMatch =
                                changeStreamOptions.matchCollectionUUIDForUpdateLookup === true ||
                                changeStreamOptions.updateLookupTarget === "namespaceAndUUID";
                            const uuidMismatch = op.changesUuid && requiresUuidMatch;
                            expectedFullDocument =
                                op.collectionExists && !uuidMismatch ? currentDoc : null;
                        }
                        expected = {
                            documentKey: {_id: doc._id},
                            fullDocument: expectedFullDocument,
                            ns: {db: testDB.getName(), coll: collNameA},
                            operationType: "update",
                        };
                        cst.assertNextChangesEqual({cursor: cursor, expectedChanges: [expected]});
                    },
                );

                // The optimized executors (Express, SBE) resolve found/notFound directly and
                // never decline on a UUID mismatch, so the predicted engine must have handled the
                // lookup with no fallback. The document may be notHandled by the main executor due
                // to stale CRI, resulting in the use of the aggregation fallback engine.
                const mainLookupEngine = expectedUpdateLookupEngine();
                const metricsByEngine = readUpdateLookupDelta(delta);
                const predictedEngineHandledIt =
                    metricsByEngine[mainLookupEngine].found +
                        metricsByEngine[mainLookupEngine].notFound ===
                    1;
                const engineThatHandledLookup =
                    !predictedEngineHandledIt &&
                    metricsByEngine.aggregation.found + metricsByEngine.aggregation.notFound === 1
                        ? "aggregation"
                        : mainLookupEngine;

                // Assert that found/notFound metrics are captured correctly for the 'expectedFullDocument'.
                const expectFound = expectedFullDocument !== null;
                assert.eq(metricsByEngine[engineThatHandledLookup].found, expectFound ? 1 : 0, {
                    engineThatHandledLookup,
                    metricsByEngine,
                });
                assert.eq(metricsByEngine[engineThatHandledLookup].notFound, expectFound ? 0 : 1, {
                    engineThatHandledLookup,
                    metricsByEngine,
                });

                for (const [otherEngine, otherLookupStats] of Object.entries(metricsByEngine)) {
                    if (otherEngine === engineThatHandledLookup) {
                        continue;
                    }

                    // The predicted engine is only allowed a single declined lookup, and only when
                    // the aggregation fallback ended up handling it instead.
                    const allowedNotHandled =
                        engineThatHandledLookup === "aggregation" &&
                        otherEngine === mainLookupEngine
                            ? 1
                            : 0;
                    assert.eq(otherLookupStats.found, 0, {
                        otherEngine,
                        otherLookupStats,
                        delta,
                    });
                    assert.eq(otherLookupStats.notFound, 0, {
                        otherEngine,
                        otherLookupStats,
                        delta,
                    });
                    assert.eq(otherLookupStats.notHandled, allowedNotHandled, {
                        otherEngine,
                        otherLookupStats,
                        delta,
                    });
                }
            });
        });
    }

    // The post-image stage strips the internal 'collectionUUID' field from update events unless
    // 'showExpandedEvents' is set. A user $match on that field must not be pushed ahead of the
    // post-image stage, otherwise the update events disappear from the stream. UUID-keyed streams
    // are restricted to mongod, so only register these cases on direct-mongod fixtures.
    if (!FixtureHelpers.isMongos(testDB)) {
        for (const [name, changeStreamOptions] of [
            ["namespaceAndUUID", {updateLookupTarget: "namespaceAndUUID"}],
            ["uuid", {updateLookupTarget: "uuid"}],
            ["deprecated flag", {matchCollectionUUIDForUpdateLookup: true}],
        ]) {
            itNotInMultiversion(`$match on internal collectionUUID with ${name}`, function () {
                withChangeStreamTest(testDB, (cst) => {
                    const cursor = cst.startWatchingChanges({
                        pipeline: [
                            {
                                $changeStream: {
                                    ...changeStreamOptions,
                                    fullDocument: "updateLookup",
                                },
                            },
                            {$match: {collectionUUID: {$exists: false}}},
                        ],
                        collection: collNameA,
                    });

                    const doc = {_id: 0, a: 1};
                    assert.commandWorked(testDB.getCollection(collNameA).insert(doc));
                    cst.assertNextChangesEqual({
                        cursor: cursor,
                        expectedChanges: [
                            {
                                documentKey: {_id: doc._id},
                                fullDocument: doc,
                                ns: {db: testDB.getName(), coll: collNameA},
                                operationType: "insert",
                            },
                        ],
                    });

                    assert.commandWorked(
                        testDB.getCollection(collNameA).update({_id: doc._id}, {$inc: {a: 1}}),
                    );
                    FixtureHelpers.awaitLastOpCommitted(testDB);
                    cst.assertNextChangesEqual({
                        cursor: cursor,
                        expectedChanges: [
                            {
                                documentKey: {_id: doc._id},
                                fullDocument: {...doc, a: 2},
                                ns: {db: testDB.getName(), coll: collNameA},
                                operationType: "update",
                            },
                        ],
                    });
                });
            });
        }
    }
});
