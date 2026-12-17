/**
 * Tests `$_internalSearchIdLookup` correctness across clustered collections, collation, and mixed `_id`
 * shapes within a single lookup batch.
 *
 * @tags: [
 *   requires_fcv_90,
 *   assumes_against_mongod_not_mongos,
 *   # The internal-client connection is marked internal by its hello; a read-preference override
 *   # would reroute the internal aggregates to a different, unmarked pooled connection, and the
 *   # server rejects internal-only stages from user connections.
 *   assumes_read_preference_unchanged,
 *   # The failpoint-orchestrated mid-batch its assert exact kill semantics and per-engine
 *   # metrics deltas, which forced replanning and repeated query execution perturb.
 *   does_not_support_repeated_reads,
 *   # Wrapping the mock-mongot pipelines in $facet breaks the failpoint orchestration and the
 *   # result shapes.
 *   do_not_wrap_aggregations_in_facets,
 *   # The tests set featureFlagSearchOptimizedIdLookup and
 *   # featureFlagSearchOptimizedIdLookupOnViews on every non-config node via
 *   # runWithParamsAllNonConfigNodes.
 *   assumes_stable_shard_list,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {
    assertDropAndRecreateCollection,
    assertDropCollection,
} from "jstests/libs/collection_drop_recreate.js";
import {ServerStatusMetrics} from "jstests/libs/query/change_stream_metrics_util.js";
import {configureFailPoint, withFailPoint} from "jstests/libs/fail_point_util.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {
    createInternalDB,
    mockMongotPipeline,
    readIdLookupDelta,
    runAggWithMockMongot,
    runAggWithMockMongotResults,
} from "jstests/libs/query/internal_search_id_lookup_util.js";
import {withClusteredColl, withCollation} from "jstests/libs/query/collection_config_decorators.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

const testDB = db.getSiblingDB(jsTestName());
const internalDB = createInternalDB(testDB.getMongo().uri, testDB.getName());

// Every config runs with the SBE fast path on except this one: it re-runs the same per-config its
// with featureFlagSearchOptimizedIdLookup off, so every lookup falls back to the plain aggregation
// local-read path.
const optimizedIdLookupOffConfig = {
    name: "optimizedIdLookup off",
    collOpts: {},
    optimizedIdLookup: false,
};

const defaultConfig = {name: "default", collOpts: {}, optimizedIdLookup: true};
const configs = [defaultConfig]
    .flatMap((config) => [config, withClusteredColl(config)])
    .flatMap((config) => [config, withCollation(config)])
    .concat(optimizedIdLookupOffConfig);

const oid = ObjectId();
// The string 'a' keeps the compound shape collation-sensitive (a string nested inside the
// compound key exercises collation-aware encoding of subobject fields) for both the found and
// the missing compound shapes below.
const compound = {a: "comp", b: 2};
const docs = [
    {_id: 1, x: "scalar"},
    {_id: "str", x: "string"},
    {_id: oid, x: "oid"},
    {_id: compound, x: "compound"},
    {_id: null, x: "null"},
    {_id: MinKey(), x: "minkey"},
    {_id: MaxKey(), x: "maxkey"},
    {_id: true, x: "bool"},
    {_id: "", x: "empty"},
    // Differ only by case. The collation configs use strength 3, which keeps them distinct.
    {_id: "a", x: "lower"},
    {_id: "A", x: "upper"},
];

// Finds the single operation tagged with 'comment' via $currentOp and kills it.
function findAndKillOpWithComment(conn, comment) {
    const adminDB = conn.getDB("admin");
    const ops = adminDB
        .aggregate([{$currentOp: {}}, {$match: {"command.comment": comment}}])
        .toArray();
    assert.eq(ops.length, 1, {ops});
    assert.commandWorked(testDB.killOp(ops[0].opid));
}

describe("$_internalSearchIdLookup", function () {
    for (const config of configs) {
        describe(config.name, function () {
            const collName = jsTestName() + "_" + config.name.replace(/[^a-zA-Z0-9]/g, "_");

            before(function () {
                const coll = assertDropAndRecreateCollection(testDB, collName, config.collOpts);
                assert.writeOK(coll.insert(docs));
            });

            after(function () {
                assertDropCollection(testDB, collName);
            });

            const configFlags = {featureFlagSearchOptimizedIdLookup: config.optimizedIdLookup};

            it("finds every `_id` shape via mocked mongot results", function () {
                runWithParamsAllNonConfigNodes(testDB, configFlags, () => {
                    assert.eq(
                        runAggWithMockMongotResults(
                            internalDB,
                            collName,
                            docs.map((d) => d._id),
                        ),
                        docs,
                    );
                });
            });

            // Mixed shapes and outcomes in one batch: no sibling's result may be corrupted, and
            // search.idLookup.<engine> must attribute each outcome to the right engine. Order is
            // asserted exactly too.
            it("drops missing/absent `_id`s, including non-scalar ones, mixed into the same batch, correctly attributed per engine", function () {
                runWithParamsAllNonConfigNodes(testDB, configFlags, () => {
                    // Fixed input: 1 (found), null (declines in SBE), "missing-str" (not found),
                    // oid (found), {a:"missing",b:9} (not found, compound), compound (found,
                    // compound), undefined (dropped by enrich() before performLookup, so absent
                    // from both cells below), minKey/maxKey/true (each declines in SBE). SBE
                    // handles every other encodable _id shape directly, on clustered and
                    // non-clustered collections alike, compound included.
                    //
                    // With optimizedIdLookup off, SBE never engages: every one of the 9 lookups
                    // that reach the stage resolves through the aggregation fallback instead.
                    const expected = config.optimizedIdLookup
                        ? {
                              sbe: {found: 3, notFound: 2, notHandled: 4},
                              aggregation: {found: 4, notFound: 0},
                          }
                        : {
                              sbe: {found: 0, notFound: 0, notHandled: 0},
                              aggregation: {found: 7, notFound: 2},
                          };

                    const delta = ServerStatusMetrics.withServerStatusMetrics(testDB, () => {
                        assert.eq(
                            runAggWithMockMongotResults(internalDB, collName, [
                                1,
                                null,
                                "missing-str",
                                oid,
                                {a: "missing", b: 9},
                                compound,
                                undefined,
                                MinKey(),
                                MaxKey(),
                                true,
                            ]),
                            [
                                {_id: 1, x: "scalar"},
                                {_id: null, x: "null"},
                                {_id: oid, x: "oid"},
                                {_id: compound, x: "compound"},
                                {_id: MinKey(), x: "minkey"},
                                {_id: MaxKey(), x: "maxkey"},
                                {_id: true, x: "bool"},
                            ],
                        );
                    });

                    const idLookup = delta.search.idLookup;
                    const sbe = idLookup.sbe || {found: 0, notFound: 0, notHandled: 0};
                    const aggregation = idLookup.aggregation || {found: 0, notFound: 0};
                    assert.eq(sbe.found, expected.sbe.found, {sbe});
                    assert.eq(sbe.notFound, expected.sbe.notFound, {sbe});
                    assert.eq(sbe.notHandled, expected.sbe.notHandled, {sbe});
                    assert.eq(aggregation.found, expected.aggregation.found, {aggregation});
                    assert.eq(aggregation.notFound, expected.aggregation.notFound, {aggregation});
                });
            });

            // Regex/array are the kNotHandled class that trips tassert 13006201 when wired with no
            // fallback. No document can be stored with either type (validIdField rejects both),
            // but mongot's index isn't constrained the same way. Correct outcome: not-found.
            it("declines and correctly reports not-found for regex and array `_id` shapes", function () {
                runWithParamsAllNonConfigNodes(testDB, configFlags, () => {
                    assert.eq(
                        runAggWithMockMongotResults(internalDB, collName, [/needle/, [1, 2, 3]]),
                        [],
                    );
                });
            });

            // Construction-only check: the $limit: 1 carrier runs off the nonexistent namespace
            // and yields nothing, so the idLookup stage never executes a single lookup here —
            // the drop-and-recreate-between-getMores it above covers the missing-ns outcome.
            it("constructs the stage cleanly when the base collection never existed", function () {
                runWithParamsAllNonConfigNodes(testDB, configFlags, () => {
                    assert.eq(
                        [],
                        runAggWithMockMongotResults(internalDB, "nonexistent_" + collName, [1]),
                    );
                });
            });

            it("getMore fails cleanly (no crash) when the collection is dropped and recreated between getMores", function () {
                runWithParamsAllNonConfigNodes(testDB, configFlags, () => {
                    const recreateCollName = collName + "_recreated";
                    const recreateColl = assertDropAndRecreateCollection(
                        testDB,
                        recreateCollName,
                        config.collOpts,
                    );
                    assert.writeOK(recreateColl.insert({_id: 1, x: "original"}));

                    const response = runAggWithMockMongot(internalDB, recreateCollName, [1]);
                    assert.eq(response.cursor.firstBatch, [], {response});

                    assertDropAndRecreateCollection(testDB, recreateCollName, config.collOpts);
                    assert.writeOK(testDB[recreateCollName].insert({_id: 1, x: "recreated"}));

                    assert.commandFailedWithCode(
                        internalDB.runCommand({
                            getMore: response.cursor.id,
                            collection: recreateCollName,
                        }),
                        ErrorCodes.QueryPlanKilled,
                    );
                });
            });

            for (const onViews of [false, true]) {
                describe(`view pipeline with featureFlagSearchOptimizedIdLookupOnViews ${onViews}`, function () {
                    const viewFlags = {
                        ...configFlags,
                        featureFlagSearchOptimizedIdLookupOnViews: onViews,
                    };
                    // The stage applies the view itself only when both flags are enabled. SBE
                    // lookup on views requires featureFlagSearchOptimizedIdLookup.
                    const stageAppliesView = config.optimizedIdLookup && onViews;

                    // The command has no collation, so the view uses the collection's collation,
                    // whichever executor applies it. The view compares the string _id "a" with
                    // "B". The simple collation compares bytes, so "a" sorts after "B". The "en"
                    // collation sorts "a" before "B".
                    it("applies the view with the collection's collation", function () {
                        runWithParamsAllNonConfigNodes(testDB, viewFlags, () => {
                            const cmpToB = config.collOpts.collation ? -1 : 1;
                            const delta = ServerStatusMetrics.withServerStatusMetrics(
                                testDB,
                                () => {
                                    assert.eq(
                                        runAggWithMockMongotResults(internalDB, collName, ["a"], {
                                            idLookupSpec: {
                                                viewPipeline: [
                                                    {$addFields: {cmpToB: {$cmp: ["$_id", "B"]}}},
                                                ],
                                            },
                                        }),
                                        [{_id: "a", x: "lower", cmpToB}],
                                    );
                                },
                            );

                            const idLookup = readIdLookupDelta(delta);
                            if (stageAppliesView) {
                                // SBE finds the document, then the stage applies the view.
                                assert.eq(
                                    idLookup.sbe,
                                    {found: 1, notFound: 0, notHandled: 0},
                                    {
                                        idLookup,
                                    },
                                );
                                assert.eq(idLookup.viewApplied, 1, {idLookup});
                            } else {
                                // The aggregation lookup runs the view itself.
                                assert.eq(
                                    idLookup.sbe,
                                    {found: 0, notFound: 0, notHandled: 0},
                                    {
                                        idLookup,
                                    },
                                );
                                assert.eq(idLookup.aggregation.found, 1, {idLookup});
                                assert.eq(idLookup.viewApplied, 0, {idLookup});
                            }
                        });
                    });

                    // The command collation becomes the view collation in idLookup's expression
                    // context. It is case-insensitive, unlike every collection collation in
                    // 'configs', so the lookup of "a" matches both "a" and "A".
                    it("keeps matching _id with the view's collation when it differs from the collection's", function () {
                        runWithParamsAllNonConfigNodes(testDB, viewFlags, () => {
                            assert.commandFailedWithCode(
                                internalDB.runCommand({
                                    aggregate: collName,
                                    pipeline: mockMongotPipeline(["a"], {
                                        viewPipeline: [{$addFields: {v: 1}}],
                                    }),
                                    cursor: {},
                                    collation: {locale: "en", strength: 2},
                                    readConcern: {},
                                    writeConcern: {},
                                }),
                                ErrorCodes.TooManyMatchingDocuments,
                            );
                        });
                    });
                });
            }
        });
    }

    // The next two tests and the 'limit' test at the end depend on the SBE lookup path: its
    // batching and its search.idLookup.sbe counters. The fixture may start with
    // featureFlagSearchOptimizedIdLookup disabled, so these tests enable it explicitly.

    // DDL between two enrich() calls of the same plan execution (searchIdLookupMaxBatchSize: 1),
    // unlike the across-getMores case above. A drop still yields the same generic QueryPlanKilled:
    // the whole executor is invalidated before the stage's own checks can run.
    it("getMore fails cleanly (no crash) when the collection is dropped between two enrichment batches of the same getMore", function () {
        runWithParamsAllNonConfigNodes(testDB, {featureFlagSearchOptimizedIdLookup: true}, () => {
            const collName = jsTestName() + "_midbatch";
            const coll = assertDropAndRecreateCollection(testDB, collName);
            assert.writeOK(
                coll.insert([
                    {_id: 1, x: "first"},
                    {_id: 2, x: "second"},
                ]),
            );

            // Let doc 1's batch finish; hang before doc 2's.
            const fp = configureFailPoint(
                testDB.getMongo(),
                "hangBeforeResultsInInternalSearchIdLookup",
                {},
                {skip: 1},
            );

            // funWithArgs re-evaluates this function in a separate shell process, so it can't close
            // over internalDB or mockMongotPipeline; the pipeline is built out here instead and
            // passed in as a plain (serializable) argument.
            //
            // One aggregate command with a real batchSize drives both single-document enrichment
            // batches itself (same as a getMore would), so no cursor needs to cross connections.
            const join = startParallelShell(
                funWithArgs(
                    function (dbName, collName, pipeline) {
                        const connInternal = connect(db.getMongo().uri).getMongo();
                        // The server rejects $_internalSearchIdLookup from user connections, so
                        // this fresh connection must mark itself as an internal client in its
                        // first hello before running the aggregate below.
                        assert.commandWorked(
                            connInternal.getDB("admin").runCommand({
                                hello: 1,
                                internalClient: {
                                    minWireVersion: NumberInt(0),
                                    maxWireVersion: NumberInt(7),
                                },
                            }),
                        );
                        assert.commandFailedWithCode(
                            connInternal.getDB(dbName).runCommand({
                                aggregate: collName,
                                pipeline: pipeline,
                                cursor: {batchSize: 10},
                                readConcern: {},
                                writeConcern: {},
                                querySettings: {queryKnobs: {searchIdLookupMaxBatchSize: 1}},
                            }),
                            ErrorCodes.QueryPlanKilled,
                        );
                    },
                    testDB.getName(),
                    collName,
                    mockMongotPipeline([1, 2], {}),
                ),
                testDB.getMongo().port,
            );

            fp.wait();
            try {
                assertDropAndRecreateCollection(testDB, collName);
                assert.writeOK(testDB[collName].insert({_id: 2, x: "recreated"}));
            } finally {
                // Release the hung op before joining: an assert above must not leave the failpoint
                // armed and the parallel shell stuck until the task timeout.
                fp.off();
                join();
            }
        });
    });

    // killOp at several points of an in-flight $_internalSearchIdLookup aggregate: hang it via a
    // failpoint, kill it while hung, expect the command to fail cleanly with Interrupted.
    // 'shouldCheckForInterrupt' is required for the hung op to observe the killOp.
    // The acquire-window scenarios interrupt each executor while it holds the per-lookup collection
    // resources: the unwind must stash them back exactly as the successful path does.
    const killOpScenarios = [
        {
            description:
                "fails cleanly when killed between two enrich calls in the same batch (SBE executor)",
            fpName: "hangBeforeResultsInInternalSearchIdLookup",
            failPointMode: {skip: 1},
            optimizedIdLookup: true,
        },
        {
            description:
                "fails cleanly when killed between two enrich calls in the same batch (aggregation executor)",
            fpName: "hangBeforeResultsInInternalSearchIdLookup",
            failPointMode: {skip: 1},
            optimizedIdLookup: false,
        },
        {
            description:
                "fails cleanly when killed while holding the per-lookup collection resources (SBE executor)",
            fpName: "hangAfterAcquiringCollectionResourcesInSBESingleDocumentLookupExecutor",
            optimizedIdLookup: true,
        },
        {
            description:
                "fails cleanly when killed while holding the per-lookup collection resources (aggregation executor)",
            fpName: "hangAfterAcquiringCollectionResourcesInInternalSearchIdLookup",
            optimizedIdLookup: false,
        },
    ];
    for (const scenario of killOpScenarios) {
        it(scenario.description, function () {
            const collName = jsTestName() + "_killop_" + scenario.description.replace(/\W+/g, "_");
            const coll = assertDropAndRecreateCollection(testDB, collName);
            assert.writeOK(
                coll.insert([
                    {_id: 1, x: "first"},
                    {_id: 2, x: "second"},
                ]),
            );

            // Every scenario needs the hung op to observe the killOp and fail with Interrupted.
            const comment = collName;
            const fpData = {shouldCheckForInterrupt: true};
            runWithParamsAllNonConfigNodes(
                testDB,
                {featureFlagSearchOptimizedIdLookup: scenario.optimizedIdLookup},
                function () {
                    // The parallel shell body: mark the connection as an internal client, then
                    // expect the killed aggregate to fail with Interrupted.
                    const runInterruptedAggregate = funWithArgs(
                        function (dbName, collName, pipeline, comment) {
                            const connInternal = connect(db.getMongo().uri).getMongo();
                            assert.commandWorked(
                                connInternal.getDB("admin").runCommand({
                                    hello: 1,
                                    internalClient: {
                                        minWireVersion: NumberInt(0),
                                        maxWireVersion: NumberInt(7),
                                    },
                                }),
                            );
                            assert.commandFailedWithCode(
                                connInternal.getDB(dbName).runCommand({
                                    aggregate: collName,
                                    pipeline: pipeline,
                                    cursor: {batchSize: 10},
                                    readConcern: {},
                                    writeConcern: {},
                                    comment,
                                }),
                                ErrorCodes.Interrupted,
                            );
                        },
                        testDB.getName(),
                        collName,
                        mockMongotPipeline([1, 2], {}),
                        comment,
                    );

                    let join;
                    try {
                        withFailPoint(
                            testDB.getMongo(),
                            scenario.fpName,
                            function (fp) {
                                join = startParallelShell(
                                    runInterruptedAggregate,
                                    testDB.getMongo().port,
                                );
                                fp.wait();
                                findAndKillOpWithComment(testDB.getMongo(), comment);

                                // Join while the failpoint is still armed.
                                const joiner = join;
                                join = null;
                                joiner();
                            },
                            {data: fpData, failPointMode: scenario.failPointMode ?? "alwaysOn"},
                        );
                    } finally {
                        if (join) {
                            join();
                        }
                    }
                },
            );

            assertDropCollection(testDB, collName);
        });
    }

    describe("view pipeline", function () {
        const collName = jsTestName() + "_views";

        before(function () {
            const coll = assertDropAndRecreateCollection(testDB, collName);
            assert.writeOK(coll.insert(docs));
        });

        after(function () {
            assertDropCollection(testDB, collName);
        });

        // With featureFlagSearchOptimizedIdLookupOnViews enabled, eligible views run after SBE lookup
        // or its aggregation fallback. Otherwise, each aggregation lookup runs the view itself.
        for (const onViews of [false, true]) {
            describe(`view pipeline with featureFlagSearchOptimizedIdLookupOnViews ${onViews}`, function () {
                // Set both flags: SBE lookup on views requires featureFlagSearchOptimizedIdLookup.
                const viewFlags = {
                    featureFlagSearchOptimizedIdLookup: true,
                    featureFlagSearchOptimizedIdLookupOnViews: onViews,
                };

                it("drops documents that the view's $match filters out", function () {
                    runWithParamsAllNonConfigNodes(testDB, viewFlags, () => {
                        const lookupIds = [1, "str", 4, oid];
                        const delta = ServerStatusMetrics.withServerStatusMetrics(testDB, () => {
                            assert.eq(
                                runAggWithMockMongotResults(internalDB, collName, lookupIds, {
                                    idLookupSpec: {
                                        viewPipeline: [
                                            {$addFields: {viewTag: "viewed"}},
                                            {$match: {$expr: {$ne: ["$x", "scalar"]}}},
                                        ],
                                    },
                                }),
                                [
                                    {_id: "str", x: "string", viewTag: "viewed"},
                                    {_id: oid, x: "oid", viewTag: "viewed"},
                                ],
                            );
                        });

                        // SBE counts _id 1 as found before the view drops it. Aggregation applies the
                        // view during lookup, so it counts _id 1 as not found.
                        const idLookup = readIdLookupDelta(delta);
                        if (onViews) {
                            assert.eq(
                                idLookup.sbe,
                                {found: 3, notFound: 1, notHandled: 0},
                                {idLookup},
                            );
                            assert.eq(
                                idLookup.aggregation.found + idLookup.aggregation.notFound,
                                0,
                                {
                                    idLookup,
                                },
                            );
                            // The stage passes every found document through the view.
                            assert.eq(idLookup.viewApplied, 3, {idLookup});
                            assert.eq(idLookup.viewLatencyCount, 3, {idLookup});
                        } else {
                            assert.eq(idLookup.viewApplied, 0, {idLookup});
                            assert.eq(idLookup.viewLatencyCount, 0, {idLookup});
                            assert.eq(
                                idLookup.sbe,
                                {found: 0, notFound: 0, notHandled: 0},
                                {idLookup},
                            );
                            assert.eq(
                                idLookup.aggregation,
                                {found: 2, notFound: 2, notHandled: 0},
                                {
                                    idLookup,
                                },
                            );
                        }
                    });
                });

                // SBE returns kNotHandled for null, true and "". With the flag enabled, the aggregation
                // fallback fetches these documents and the stage applies the view.
                it("applies the view after both the SBE lookup and the aggregation fallback", function () {
                    runWithParamsAllNonConfigNodes(testDB, viewFlags, () => {
                        const mixedDocs = [
                            {_id: 1, x: "scalar"},
                            {_id: compound, x: "compound"},
                            {_id: null, x: "null"},
                            {_id: true, x: "bool"},
                            {_id: "", x: "empty"},
                        ];
                        const delta = ServerStatusMetrics.withServerStatusMetrics(testDB, () => {
                            assert.eq(
                                runAggWithMockMongotResults(
                                    internalDB,
                                    collName,
                                    mixedDocs.map((d) => d._id),
                                    {
                                        idLookupSpec: {
                                            viewPipeline: [{$addFields: {viewTag: "viewed"}}],
                                        },
                                    },
                                ),
                                mixedDocs.map((d) => ({...d, viewTag: "viewed"})),
                            );
                        });

                        const idLookup = readIdLookupDelta(delta);
                        if (onViews) {
                            assert.eq(
                                idLookup.sbe,
                                {found: 2, notFound: 0, notHandled: 3},
                                {idLookup},
                            );
                            assert.eq(idLookup.aggregation.found, 3, {idLookup});
                            // Documents found by both SBE and the aggregation fallback go through the
                            // view.
                            assert.eq(idLookup.viewApplied, 5, {idLookup});
                            assert.eq(idLookup.viewLatencyCount, 5, {idLookup});
                        } else {
                            assert.eq(
                                idLookup.sbe,
                                {found: 0, notFound: 0, notHandled: 0},
                                {idLookup},
                            );
                            assert.eq(idLookup.aggregation.found, 5, {idLookup});
                            assert.eq(idLookup.viewApplied, 0, {idLookup});
                            assert.eq(idLookup.viewLatencyCount, 0, {idLookup});
                        }
                    });
                });
            });
        }
    });

    // remainingDocumentsToEmit() caps 'limit' by found documents, not documents seen: a window of
    // misses must not stop the pull early. Its own return value (limit minus returned) bounds the
    // next window's pull directly, so no explicit maxBatchSize override is needed to keep windows
    // small near the limit boundary. The metrics assertion below proves ids 4/5/6 never reach the
    // stage, which the result array alone can't distinguish from "pulled everything but truncated
    // the output".
    it("stops after 'limit' found documents despite interleaved misses across single-document windows", function () {
        runWithParamsAllNonConfigNodes(testDB, {featureFlagSearchOptimizedIdLookup: true}, () => {
            const collName = jsTestName() + "_limit";
            const coll = assertDropAndRecreateCollection(testDB, collName);
            assert.writeOK(
                coll.insert([
                    {_id: 1, x: "found1"},
                    {_id: 3, x: "found2"},
                    {_id: 5, x: "found3"},
                ]),
            );

            // Alternates present/missing ids so the limit (2) is satisfied by the 1st and 3rd input
            // (id=2's miss in between doesn't count against it), ids 4/5/6 must never be enriched.
            const lookupIds = [1, 2, 3, 4, 5, 6];
            const delta = ServerStatusMetrics.withServerStatusMetrics(testDB, () => {
                assert.eq(
                    runAggWithMockMongotResults(internalDB, collName, lookupIds, {
                        idLookupSpec: {limit: 2},
                    }),
                    [
                        {_id: 1, x: "found1"},
                        {_id: 3, x: "found2"},
                    ],
                );
            });

            // Found: ids 1 and 3. Not-found: only id 2's miss; the limit must stop the pull before
            // id 4 (and thus ids 5/6) ever reaches the stage.
            const sbe = (delta.search && delta.search.idLookup && delta.search.idLookup.sbe) || {};
            assert.eq(sbe.found, 2, {sbe});
            assert.eq(sbe.notFound, 1, {sbe});
        });
    });
});
