/**
 * Verifies that NDV estimates served from persisted statistics (analyze statType "fieldStats")
 * are surfaced in explain output as queryPlanner.fieldStatsMetadata.<ns>.ndv for queries that go
 * through the join optimizer.
 *
 * @tags: [
 *   featureFlagPersistentStats,
 *   requires_fcv_91,
 *   requires_sbe,
 * ]
 */
import {extractUUIDFromObject} from "jstests/libs/uuid_util.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getQueryPlanner} from "jstests/libs/query/analyze_plan.js";
import {
    assertAllJoinsUseMethod,
    joinTestWrapper,
    setNonArrayValidator,
} from "jstests/libs/query/join_utils.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

describe("persistedNdv in join explain", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({
            setParameter: {
                featureFlagPersistentStats: true,
                featureFlagQueryTypeInference: true,
                internalQueryEnablePersistentNDVStats: true,
            },
        });
        this.db = this.conn.getDB("test");

        this.orders = this.db[jsTestName() + "_orders"];
        this.products = this.db[jsTestName() + "_products"];
        assert.commandWorked(
            this.orders.insertMany(
                Array.from({length: 100}, (_, i) => ({_id: i, productId: i % 10, qty: i})),
            ),
        );
        // "sku" is deliberately non-unique: for unique join keys the join optimizer skips
        // estimateNDV() entirely and uses the collection cardinality.
        assert.commandWorked(
            this.products.insertMany(Array.from({length: 10}, (_, i) => ({_id: i, sku: i % 5}))),
        );
        setNonArrayValidator(this.orders, ["productId"]);
        setNonArrayValidator(this.products, ["sku"]);

        this.pipeline = [
            {
                $lookup: {
                    from: this.products.getName(),
                    localField: "productId",
                    foreignField: "sku",
                    as: "product",
                },
            },
            {$unwind: "$product"},
        ];
    });

    after(function () {
        MongoRunner.stopMongod(this.conn);
    });

    it("surfaces persistedNdv for the namespaces served from persisted statistics", function () {
        // A single call with an array key persists one single-field statistic per path, including
        // paths the join does not use ("qty", "_id"); the join serves the ones it needs.
        assert.commandWorked(
            this.db.runCommand({
                analyze: this.orders.getName(),
                statType: "fieldStats",
                key: ["productId", "qty"],
            }),
        );
        assert.commandWorked(
            this.db.runCommand({
                analyze: this.products.getName(),
                statType: "fieldStats",
                key: ["sku", "_id"],
            }),
        );

        // Each path of an array key gets its own persisted document, including the paths the
        // join does not use.
        const persistedPaths = (coll) => {
            const uuid = extractUUIDFromObject(coll.getUUID());
            return this.db["system.stats.fieldStats"]
                .find({_id: {$regex: `\\|${uuid}\\|`}})
                .toArray()
                .map((doc) => doc._id.split("|").slice(2, -1).join("|"));
        };
        assert.sameMembers(persistedPaths(this.orders), ["productId", "qty"]);
        assert.sameMembers(persistedPaths(this.products), ["_id", "sku"]);

        joinTestWrapper(this.db, () => {
            assert.commandWorked(
                this.db.adminCommand({setParameter: 1, internalEnableJoinOptimization: true}),
            );

            const explain = this.orders.explain().aggregate(this.pipeline);
            const queryPlanner = getQueryPlanner(explain);
            assert(
                queryPlanner.winningPlan.usedJoinOptimization,
                "expected join optimization to be used",
                {winningPlan: queryPlanner.winningPlan},
            );

            const fieldStatsMetadata = queryPlanner.fieldStatsMetadata;
            assert(fieldStatsMetadata, "expected fieldStatsMetadata", {queryPlanner});

            // Both sides of the edge have persisted statistics, so the join optimizer consults
            // both for the two-sided NDV estimate and both namespaces surface their served
            // statistics, in sorted order.
            assert.eq(
                Object.keys(fieldStatsMetadata),
                [this.orders.getFullName(), this.products.getFullName()].sort(),
                "expected served statistics from both sides of the join edge",
                {fieldStatsMetadata},
            );
            const ordersNdv = fieldStatsMetadata[this.orders.getFullName()].ndv;
            assert(ordersNdv, "expected ndv metadata for orders", {fieldStatsMetadata});
            assert.eq(ordersNdv.length, 1, "expected one served entry", {ordersNdv});
            assert.eq(ordersNdv[0].fieldPaths, ["productId"], "unexpected fieldPaths", {ordersNdv});
            const productsNdv = fieldStatsMetadata[this.products.getFullName()].ndv;
            assert(productsNdv, "expected ndv metadata for products", {fieldStatsMetadata});
            assert.eq(productsNdv.length, 1, "expected one served entry", {productsNdv});
            assert.eq(productsNdv[0].fieldPaths, ["sku"], "unexpected fieldPaths", {productsNdv});
            assert(productsNdv[0].collectedAt instanceof Date, "collectedAt must be a date", {
                productsNdv,
            });
        });
    });

    it("surfaces composite persistedNdv for a two-field join", function () {
        const orders = this.db[jsTestName() + "_orders_composite"];
        const products = this.db[jsTestName() + "_products_composite"];
        assert.commandWorked(
            orders.insertMany(
                Array.from({length: 100}, (_, i) => ({_id: i, productId: i % 10, region: i % 2})),
            ),
        );
        // Both join keys are non-unique, individually and as a pair, so the join optimizer
        // requests the composite NDV instead of shortcutting through index uniqueness.
        assert.commandWorked(
            products.insertMany(
                Array.from({length: 20}, (_, i) => ({_id: i, sku: i % 5, region: i % 2})),
            ),
        );
        setNonArrayValidator(orders, ["productId", "region"]);
        setNonArrayValidator(products, ["sku", "region"]);

        // Deliberately unsorted key order; the persisted statistic is canonically sorted.
        assert.commandWorked(
            this.db.runCommand({
                analyze: products.getName(),
                statType: "compoundNdv",
                key: ["sku", "region"],
            }),
        );

        // Two equality predicates on one join edge: both are $expr equalities, selecting the
        // strict tuple variant of the composite statistic.
        const pipeline = [
            {
                $lookup: {
                    from: products.getName(),
                    as: "product",
                    let: {p: "$productId", r: "$region"},
                    pipeline: [
                        {
                            $match: {
                                $expr: {
                                    $and: [{$eq: ["$sku", "$$p"]}, {$eq: ["$region", "$$r"]}],
                                },
                            },
                        },
                    ],
                },
            },
            {$unwind: "$product"},
        ];

        joinTestWrapper(this.db, () => {
            assert.commandWorked(
                this.db.adminCommand({setParameter: 1, internalEnableJoinOptimization: true}),
            );

            const explain = orders.explain().aggregate(pipeline);
            const queryPlanner = getQueryPlanner(explain);
            assert(queryPlanner.winningPlan.usedJoinOptimization, "expected join optimization", {
                winningPlan: queryPlanner.winningPlan,
            });

            const persistedNdv = queryPlanner.fieldStatsMetadata[products.getFullName()].ndv;
            assert(persistedNdv, "expected composite ndv metadata", {
                fieldStatsMetadata: queryPlanner.fieldStatsMetadata,
            });
            assert.eq(persistedNdv.length, 1, "expected one served entry", {persistedNdv});
            assert.eq(persistedNdv[0].fieldPaths, ["region", "sku"], "unexpected fieldPaths", {
                persistedNdv,
            });
        });
    });

    it("bypasses and restores persisted composite NDV and samples when the knob is toggled", function () {
        const orders = this.db[jsTestName() + "_orders_composite_toggle"];
        const products = this.db[jsTestName() + "_products_composite_toggle"];
        const sampleSize = 10;
        assert.commandWorked(
            orders.insertMany(
                Array.from({length: 100}, (_, i) => ({_id: i, productId: i % 10, region: i % 2})),
            ),
        );
        // Both join keys are non-unique, individually and as a pair, so the join optimizer
        // requests the composite NDV instead of shortcutting through index uniqueness.
        assert.commandWorked(
            products.insertMany(
                Array.from({length: 20}, (_, i) => ({_id: i, sku: i % 5, region: i % 2})),
            ),
        );
        setNonArrayValidator(orders, ["productId", "region"]);
        setNonArrayValidator(products, ["sku", "region"]);

        // Two equality predicates on one join edge: both are $expr equalities, selecting the
        // strict tuple variant of the composite statistic.
        const pipeline = [
            {
                $lookup: {
                    from: products.getName(),
                    as: "product",
                    let: {p: "$productId", r: "$region"},
                    pipeline: [
                        {
                            $match: {
                                $expr: {
                                    $and: [{$eq: ["$sku", "$$p"]}, {$eq: ["$region", "$$r"]}],
                                },
                            },
                        },
                    ],
                },
            },
            {$unwind: "$product"},
        ];

        runWithParamsAllNonConfigNodes(
            this.db,
            {
                // internalQueryDisablePersistentStats via setParameter is not part of the plan
                // cache key and only affects fresh planning; disable the join plan cache so each
                // toggle re-plans.
                internalEnableJoinPlanCache: false,
                internalSamplingSizeOverride: sampleSize,
                internalJoinPlanSamplingSize: sampleSize,
            },
            () => {
                // Deliberately unsorted key order; the persisted statistic is canonically sorted.
                assert.commandWorked(
                    this.db.runCommand({
                        analyze: products.getName(),
                        statType: "compoundNdv",
                        key: ["sku", "region"],
                    }),
                );
                for (const coll of [orders, products]) {
                    assert.commandWorked(
                        this.db.runCommand({analyze: coll.getName(), statType: "sample"}),
                    );
                }

                joinTestWrapper(this.db, () => {
                    assert.commandWorked(
                        this.db.adminCommand({
                            setParameter: 1,
                            internalEnableJoinOptimization: true,
                        }),
                    );

                    const explainJoin = () => {
                        const queryPlanner = getQueryPlanner(orders.explain().aggregate(pipeline));
                        assert(
                            queryPlanner.winningPlan.usedJoinOptimization,
                            "expected join optimization",
                            {
                                winningPlan: queryPlanner.winningPlan,
                            },
                        );
                        return queryPlanner;
                    };
                    const assertSampleSources = (queryPlanner, expectedSource) => {
                        for (const coll of [orders, products]) {
                            const sampleMeta =
                                queryPlanner.ceSamplingMetadata?.[coll.getFullName()];
                            assert.eq(
                                sampleMeta?.sampleSource,
                                expectedSource,
                                `expected ${expectedSource} sample for ${coll.getFullName()}`,
                                {sampleMeta, queryPlanner},
                            );
                        }
                    };
                    const assertPersistedStats = () => {
                        const queryPlanner = explainJoin();
                        const persistedNdv =
                            queryPlanner.fieldStatsMetadata?.[products.getFullName()]?.ndv;
                        // Explain records only statistics actually served to the optimizer.
                        assert(persistedNdv, "expected composite ndv metadata", {queryPlanner});
                        assert.eq(persistedNdv.length, 1, "expected one served entry", {
                            persistedNdv,
                        });
                        assert.eq(
                            persistedNdv[0].fieldPaths,
                            ["region", "sku"],
                            "unexpected fieldPaths",
                            {
                                persistedNdv,
                            },
                        );
                        assertSampleSources(queryPlanner, "persisted");
                    };

                    assertPersistedStats();
                    runWithParamsAllNonConfigNodes(
                        this.db,
                        {internalQueryDisablePersistentStats: true},
                        () => {
                            const queryPlanner = explainJoin();
                            assert(
                                !queryPlanner.fieldStatsMetadata?.[products.getFullName()]?.ndv,
                                "expected no persisted composite NDV when internalQueryDisablePersistentStats is true",
                                {queryPlanner},
                            );
                            assertSampleSources(queryPlanner, "onTheFly");
                        },
                    );
                    // The same persisted statistics must be usable again without analyze or data changes.
                    assertPersistedStats();
                });
            },
        );
    });

    it("serves the all-match composite statistic when costing an index scan for INLJ", function () {
        const orders = this.db[jsTestName() + "_orders_inlj"];
        const products = this.db[jsTestName() + "_products_inlj"];
        assert.commandWorked(orders.insertMany([{productId: 1}, {productId: 2}]));
        assert.commandWorked(
            products.insertMany([
                {sku: 1},
                {sku: 1, region: null},
                {sku: 2, region: 1},
                {sku: 2, region: 1},
            ]),
        );
        assert.commandWorked(orders.createIndex({productId: 1}));
        assert.commandWorked(products.createIndex({sku: 1, region: 1}));
        assert.commandWorked(
            this.db.runCommand({
                analyze: products.getName(),
                statType: "compoundNdv",
                key: ["sku", "region"],
            }),
        );

        // SERVER-134537: estimating the cost of scanning {sku: 1, region: 1} needs the
        // distinct index-key count, treating missing as null in both fields.
        // The join only compares "sku", so the two-field persisted statistic is used by index costing.
        const pipeline = [
            {$match: {sku: {$gte: 1}}},
            {
                $lookup: {
                    from: orders.getName(),
                    localField: "sku",
                    foreignField: "productId",
                    as: "order",
                },
            },
            {$unwind: "$order"},
        ];

        joinTestWrapper(this.db, () => {
            assert.commandWorked(
                this.db.adminCommand({
                    setParameter: 1,
                    internalEnableJoinOptimization: true,
                    internalJoinEnumerateCollScanPlans: false,
                }),
            );
            const aggOptions = {
                querySettings: {queryKnobs: {enableHashJoin: false, enableNestedLoopJoin: false}},
            };
            const explain = products.explain().aggregate(pipeline, aggOptions);
            assertAllJoinsUseMethod(explain, "INLJ");

            const queryPlanner = getQueryPlanner(explain);
            const persistedNdv = queryPlanner.fieldStatsMetadata?.[products.getFullName()]?.ndv;
            assert(persistedNdv, "expected persisted NDV metadata", {queryPlanner});
            assert.eq(
                persistedNdv[0].fieldPaths,
                ["region", "sku"],
                "expected persisted composite NDV",
                {queryPlanner},
            );
        });
        assert(orders.drop());
        assert(products.drop());
    });

    it("serves the composite statistic for mixed equality semantics", function () {
        const orders = this.db[jsTestName() + "_orders_mixed"];
        const products = this.db[jsTestName() + "_products_mixed"];
        assert.commandWorked(
            orders.insertMany(
                Array.from({length: 100}, (_, i) => ({_id: i, productId: i % 10, region: i % 2})),
            ),
        );
        assert.commandWorked(
            products.insertMany(
                Array.from({length: 20}, (_, i) => ({_id: i, sku: i % 5, region: i % 2})),
            ),
        );
        setNonArrayValidator(orders, ["productId", "region"]);
        setNonArrayValidator(products, ["sku", "region"]);

        assert.commandWorked(
            this.db.runCommand({
                analyze: products.getName(),
                statType: "compoundNdv",
                key: ["sku", "region"],
            }),
        );

        // localField/foreignField contributes a regular-equality predicate on "sku" and the
        // $expr contributes a strict one on "region", so the served sketch is the variant
        // folding "sku".
        const pipeline = [
            {
                $lookup: {
                    from: products.getName(),
                    localField: "productId",
                    foreignField: "sku",
                    as: "product",
                    let: {r: "$region"},
                    pipeline: [{$match: {$expr: {$eq: ["$region", "$$r"]}}}],
                },
            },
            {$unwind: "$product"},
        ];

        joinTestWrapper(this.db, () => {
            assert.commandWorked(
                this.db.adminCommand({setParameter: 1, internalEnableJoinOptimization: true}),
            );

            const explain = orders.explain().aggregate(pipeline);
            const queryPlanner = getQueryPlanner(explain);
            assert(queryPlanner.winningPlan.usedJoinOptimization, "expected join optimization", {
                winningPlan: queryPlanner.winningPlan,
            });

            const persistedNdv = queryPlanner.fieldStatsMetadata[products.getFullName()].ndv;
            assert(persistedNdv, "expected composite ndv metadata", {
                fieldStatsMetadata: queryPlanner.fieldStatsMetadata,
            });
            assert.eq(persistedNdv[0].fieldPaths, ["region", "sku"], "unexpected fieldPaths", {
                persistedNdv,
            });
        });
    });

    it("omits persistedNdv when no statistics are served", function () {
        joinTestWrapper(this.db, () => {
            assert.commandWorked(
                this.db.adminCommand({
                    setParameter: 1,
                    internalEnableJoinOptimization: true,
                    // Disable consumption; the statistics from the previous test stay persisted.
                    internalQueryEnablePersistentNDVStats: false,
                }),
            );

            const explain = this.orders.explain().aggregate(this.pipeline);
            const queryPlanner = getQueryPlanner(explain);
            assert(queryPlanner.winningPlan.usedJoinOptimization, "expected join optimization", {
                winningPlan: queryPlanner.winningPlan,
            });

            // With consumption disabled nothing is served, so the whole section is omitted.
            assert(!queryPlanner.fieldStatsMetadata, "expected no fieldStatsMetadata", {
                queryPlanner,
            });
            assert.commandWorked(
                this.db.adminCommand({
                    setParameter: 1,
                    internalQueryEnablePersistentNDVStats: true,
                }),
            );
        });
    });
});
