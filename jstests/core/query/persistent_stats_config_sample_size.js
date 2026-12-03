/**
 * Verifies that the cost-based ranker and the join optimizer sample a collection at the
 * 'sampleSize' and 'joinSampleSize' configured with collMod 'persistentStatsConfig', in preference
 * to the internalSamplingSizeOverride and internalJoinPlanSamplingSize knobs.
 *
 * @tags: [
 *   # setParametersOnAllNonConfigNodes requires a stable shard list.
 *   assumes_stable_shard_list,
 *   # TODO(SERVER-138605): Remove once persistentStatsConfig is stripped from collection options on
 *   # FCV downgrade.
 *   cannot_run_during_upgrade_downgrade,
 *   # setParameter to enable the CBR and JOO knobs is not failover-tolerant.
 *   does_not_support_stepdowns,
 *   # The aggregate explain cannot run inside the multi-statement transaction override.
 *   does_not_support_transactions,
 *   # Join optimization does not trigger on implicit time-series collections.
 *   exclude_from_timeseries_crud_passthrough,
 *   # The join optimization is not used on clustered collections, which the suite creates implicitly.
 *   expects_explicit_underscore_id_index,
 *   featureFlagPersistentStats,
 *   featureFlagPersistentStatsCatalog,
 *   # setParameter calls to enable CBR may hang on nodes having an initial sync.
 *   incompatible_with_initial_sync,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {getQueryPlanner} from "jstests/libs/query/analyze_plan.js";
import {
    getPlanRankerConfig,
    setPlanRankerConfigOnAllNonConfigNodes,
} from "jstests/libs/query/cbr_utils.js";
import {joinTestWrapper} from "jstests/libs/query/join_utils.js";
import {
    assertPersistedSampleMetadataAbsent,
    readPersistentStatsConfig,
} from "jstests/libs/query/persistent_samples_utils.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

// Each collection size differs from the knob size it overrides, so the sampled size shows which of
// the two was used. Every size is below the document count of the collection it samples so that sampling does not fall back to a full collection scan.
const knobSampleSize = 5;
const knobJoinSampleSize = 5;
const ordersCollSampleSize = 12;
const ordersCollJoinSampleSize = 8;
const productsCollJoinSampleSize = 7;

const orders = db[jsTestName() + "_orders"];
const products = db[jsTestName() + "_products"];

// Two indexes give the cost-based ranker several plans to rank.
const cbrFilter = {productId: {$lt: 5}, qty: {$lt: 50}};

const joinPipeline = [
    {
        $lookup: {
            from: products.getName(),
            localField: "productId",
            foreignField: "_id",
            as: "product",
        },
    },
    {$unwind: "$product"},
];

// A null size removes it from the collection's configuration.
function setCollSampleSizes(coll, sizes) {
    const samples = Object.fromEntries(
        Object.entries(sizes).filter(([, size]) => size !== undefined),
    );
    assert.commandWorked(
        db.runCommand({collMod: coll.getName(), persistentStatsConfig: {samples}}),
    );
}

// Chunk sampling, which CBR uses by default, returns a variable number of documents, so the drawn
// count is only checked when 'exactDocCount' is set.
function assertSampleSize(ceSamplingMetadata, coll, expectedSize, {exactDocCount = false} = {}) {
    const meta = ceSamplingMetadata?.[coll.getFullName()];
    assert(meta, "expected ceSamplingMetadata entry", {coll: coll.getName(), ceSamplingMetadata});
    assertPersistedSampleMetadataAbsent(meta);
    assert.eq(meta.sampleRequestedDocCount, expectedSize, "unexpected requested sample size", {
        meta,
    });
    if (exactDocCount) {
        assert.eq(meta.sampleDocCount, expectedSize, "unexpected sample size", {meta});
    }
}

// Explains a query that only the cost-based ranker plans, and returns its plan.
function explainCbrQuery() {
    const priorConfig = getPlanRankerConfig(db);
    try {
        setPlanRankerConfigOnAllNonConfigNodes(db.getMongo(), {
            featureFlagCostBasedRanker: true,
            internalQueryPlanRanker: "costBased",
            internalQueryCBRCEMode: "samplingCE",
            internalSamplingSizeOverride: knobSampleSize,
        });
        return getQueryPlanner(orders.find(cbrFilter).explain());
    } finally {
        setPlanRankerConfigOnAllNonConfigNodes(db.getMongo(), priorConfig);
    }
}

// Explains the $lookup query and returns its plan, or undefined where join optimization doesn't run
// reliably: it doesn't trigger on sharded collections, nor on unsharded collections that the sharding
// catalog tracks (they may live on different shards), and a running balancer can move unsharded
// collections between shards at any point.
function explainJoinQuery() {
    if (
        TestData.runningWithBalancer ||
        FixtureHelpers.isTracked(orders) ||
        FixtureHelpers.isTracked(products)
    ) {
        return undefined;
    }
    const params = {
        internalEnableJoinOptimization: true,
        internalJoinPlanSamplingSize: knobJoinSampleSize,
    };
    let queryPlanner;
    joinTestWrapper(db, () =>
        runWithParamsAllNonConfigNodes(db, params, () => {
            queryPlanner = getQueryPlanner(orders.explain().aggregate(joinPipeline));
        }),
    );
    return queryPlanner;
}

function assertCbrSampleSize(queryPlanner, expectedSize) {
    assertSampleSize(queryPlanner.ceSamplingMetadata, orders, expectedSize);
}

function assertJoinSampleSizes(queryPlanner, expectedOrdersSize, expectedProductsSize) {
    assert(queryPlanner.winningPlan.usedJoinOptimization, "expected join optimization to be used", {
        winningPlan: queryPlanner.winningPlan,
    });
    const {ceSamplingMetadata} = queryPlanner;
    const exact = {exactDocCount: true};
    assertSampleSize(ceSamplingMetadata, orders, expectedOrdersSize, exact);
    assertSampleSize(ceSamplingMetadata, products, expectedProductsSize, exact);
}

describe("sample size with collMod persistentStatsConfig", function () {
    before(function () {
        orders.drop();
        products.drop();
        const ordersBulk = orders.initializeUnorderedBulkOp();
        for (let i = 0; i < 100; i++) {
            ordersBulk.insert({_id: i, productId: i % 10, qty: i});
        }
        assert.commandWorked(ordersBulk.execute());
        const productsBulk = products.initializeUnorderedBulkOp();
        for (let i = 0; i < 10; i++) {
            productsBulk.insert({_id: i, name: "product_" + i, price: i * 5});
        }
        assert.commandWorked(productsBulk.execute());

        assert.commandWorked(orders.createIndexes([{productId: 1}, {qty: 1}]));
        // Dummy indexes to provide path arrayness info required by the join optimizer.
        assert.commandWorked(orders.createIndex({dummy: 1, productId: 1}));
        assert.commandWorked(products.createIndex({dummy: 1, _id: 1}));
    });

    after(function () {
        orders.drop();
        products.drop();
    });

    it("uses the collection sample sizes over the knobs", function () {
        setCollSampleSizes(orders, {
            sampleSize: ordersCollSampleSize,
            joinSampleSize: ordersCollJoinSampleSize,
        });
        setCollSampleSizes(products, {joinSampleSize: productsCollJoinSampleSize});
        assert.docEq(readPersistentStatsConfig(db, orders.getName()), {
            samples: {sampleSize: ordersCollSampleSize, joinSampleSize: ordersCollJoinSampleSize},
        });

        const cbrQueryPlanner = explainCbrQuery();
        assertCbrSampleSize(cbrQueryPlanner, ordersCollSampleSize);

        const joinQueryPlanner = explainJoinQuery();
        if (joinQueryPlanner) {
            assertJoinSampleSizes(
                joinQueryPlanner,
                ordersCollJoinSampleSize,
                productsCollJoinSampleSize,
            );
        }
    });

    it("falls back to the knobs once the collection sample sizes are removed", function () {
        setCollSampleSizes(orders, {sampleSize: null, joinSampleSize: null});
        setCollSampleSizes(products, {joinSampleSize: null});
        assert.eq(readPersistentStatsConfig(db, orders.getName()), undefined);

        const cbrQueryPlanner = explainCbrQuery();
        assertCbrSampleSize(cbrQueryPlanner, knobSampleSize);

        const joinQueryPlanner = explainJoinQuery();
        if (joinQueryPlanner) {
            assertJoinSampleSizes(joinQueryPlanner, knobJoinSampleSize, knobJoinSampleSize);
        }
    });
});
