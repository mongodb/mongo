/**
 * Ensures that the join optimizer populates estimate information (e.g., CE) in the explain output.
 * @tags: [
 *   requires_fcv_90,
 *   requires_sbe
 * ]
 */

import {
    getWinningPlanFromExplain,
    getAllPlanStages,
    getQueryPlanner,
    getRejectedPlans,
} from "jstests/libs/query/analyze_plan.js";
import {
    JoinOptStage,
    plannerStageIsJoinOptNode,
    setNonArrayValidator,
} from "jstests/libs/query/join_utils.js";
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";

let conn = MongoRunner.runMongod({
    setParameter: {
        featureFlagPathArrayness: true,
        featureFlagPersistentStats: true,
        featureFlagQueryTypeInference: true,
    },
});

const db = conn.getDB("test");

if (!FeatureFlagUtil.isEnabled(db, "PersistentStats")) {
    jsTest.log.info(`Skipping ${jsTestName()}: featureFlagPersistentStats is not enabled`);
    MongoRunner.stopMongod(conn);
    quit();
}

const coll1 = db[jsTestName()];
const coll2 = db[jsTestName() + "_2"];
const coll3 = db[jsTestName() + "_3"];

coll1.drop();
coll2.drop();
coll3.drop();

let docs = [];
for (let i = 0; i < 100; i++) {
    docs.push({_id: i, a: i, b: i, c: i, d: i});
}
assert.commandWorked(coll1.insertMany(docs));
assert.commandWorked(coll2.insertMany(docs));
assert.commandWorked(coll3.insertMany(docs));
assert.commandWorked(coll3.createIndex({d: 1}));
for (const coll of [coll1, coll2, coll3]) {
    setNonArrayValidator(coll, ["a", "b", "c", "d"]);
}

function validateJoinCostComponents(
    explain,
    expectedInnerCardinalityBeforeJoinEstimate,
    expectedNdvSource,
) {
    const winningStages = getAllPlanStages(getWinningPlanFromExplain(explain));
    const joinStages = winningStages.filter(plannerStageIsJoinOptNode);
    assert.gt(joinStages.length, 0, "Expected join opt stages", {explain});

    for (const stage of joinStages) {
        assert(
            stage.hasOwnProperty("joinCostComponents"),
            "joinCostComponents missing from join opt stage",
            {stage},
        );
        const c = stage.joinCostComponents;

        // All join types expose these numeric fields.
        for (const field of [
            "docsProcessed",
            "docsOutput",
            "docsTransmitted",
            "sequentialIOs",
            "randomIOs",
            "localOpCost",
            "totalCost",
        ]) {
            assert(c.hasOwnProperty(field), field + " missing from joinCostComponents", {field, c});
            assert.gte(c[field], 0, field + " must be non-negative", {field, c});
        }

        // The breakdown's totalCost duplicates the costEstimate.
        assert.eq(c.totalCost, stage.costEstimate, "totalCost does not match costEstimate", {
            stage,
        });

        // Each join embedding node reports the NDV estimate(s) and their provenance behind the
        // join edge(s) it applies.
        assert(
            stage.hasOwnProperty("joinSelectivityEstimates"),
            "joinSelectivityEstimates missing from join stage",
            {stage},
        );
        assert.gt(
            stage.joinSelectivityEstimates.length,
            0,
            "Expected at least one join selectivity estimate",
            {stage},
        );
        const childNamespaces = [coll1.getFullName(), coll2.getFullName(), coll3.getFullName()];
        for (const est of stage.joinSelectivityEstimates) {
            assert.eq(est.ndvs.length, 1, "Expected a single ndv", {est});
            const [ndv] = est.ndvs;
            assert.gte(ndv.ndv, 0, "ndv must be non-negative", {est});
            assert.eq(ndv.ndvSource, expectedNdvSource, "Unexpected ndvSource", est);
            assert(
                childNamespaces.includes(ndv.nss),
                "Expected ndv namespace to be one of the joined collections",
                {stage, childNamespaces, nss: ndv.nss},
            );
        }

        if (stage.stage == JoinOptStage.kIndexedNestedLoopJoin) {
            const validMackertLohmanCases = new Set([
                "collection-fits-cache",
                "returned-docs-fit-cache",
                "partial-eviction",
            ]);
            assert(
                c.hasOwnProperty("mackertLohmanCase"),
                "mackertLohmanCase missing from INLJ costComponents",
                {c},
            );
            assert(
                validMackertLohmanCases.has(c.mackertLohmanCase),
                "Unexpected mackertLohmanCase value",
                {c},
            );

            assert.eq(
                expectedInnerCardinalityBeforeJoinEstimate,
                stage.innerCardinalityBeforeJoinEstimate,
                "innerCardinalityBeforeJoinEstimate must be the RHS cardinality after its own " +
                    "predicates",
                {stage},
            );
        } else {
            assert(
                !c.hasOwnProperty("mackertLohmanCase"),
                "Unexpected mackertLohmanCase outside INLJ node",
                {stage},
            );
        }
    }
}

function explainWithDetailedJoinExplain(coll, pipeline) {
    return coll
        .explain()
        .aggregate(pipeline, {querySettings: {queryKnobs: {enableDetailedJoinExplain: true}}});
}

function assertJoinOptimizerMetrics(queryPlanner) {
    const joinMetrics = queryPlanner.joinOptimizer.metrics;
    assert(joinMetrics, "metrics missing from queryPlanner.joinOptimizer", {queryPlanner});

    // The outer phase metrics are always populated when join optimization ran.
    for (const field of [
        "joinModelingTimeMicros",
        "typeInferenceTimeMicros",
        "sbeLoweringTimeMicros",
        "numTypeInferenceRequests",
        "numNonArrayTypeInferenceRequests",
    ]) {
        assert(joinMetrics.hasOwnProperty(field), field + " missing from joinOptimizer.metrics", {
            field,
            joinMetrics,
        });
        assert.gte(joinMetrics[field], 0, field + " must be >= 0", {field, joinMetrics});
    }
    assert.lte(
        joinMetrics.numNonArrayTypeInferenceRequests,
        joinMetrics.numTypeInferenceRequests,
        "non-array type inference requests must be a subset of type inference requests",
        {joinMetrics},
    );

    // The plan enumeration metrics are present because explain never consults the join plan cache,
    // so join optimization always runs plan enumeration on an explain.
    for (const field of [
        "samplingTimeMicros",
        "cbrPlanningTimeMicros",
        "planEnumerationTimeMicros",
        "ceTimeMicros",
    ]) {
        assert(joinMetrics.hasOwnProperty(field), field + " missing from joinOptimizer.metrics", {
            field,
            joinMetrics,
        });
    }
}

// Runs the pipeline, and asserts that the join optimizer was used and that estimate information is
// present in the explain output.
function runTest(pipeline, expectRejected) {
    // Ensure stable on-disk sizes.
    assert.commandWorked(db.adminCommand({fsync: 1}));
    const explain = coll1.explain().aggregate(pipeline);

    const queryPlanner = getQueryPlanner(explain);
    const usedJoinOptimization = queryPlanner.winningPlan.hasOwnProperty("usedJoinOptimization")
        ? queryPlanner.winningPlan.usedJoinOptimization
        : false;
    assert(usedJoinOptimization, "Join optimizer was not used as expected", {explain});

    const joinOptimizer = queryPlanner.joinOptimizer;
    assert(joinOptimizer, "joinOptimizer missing from queryPlanner", {queryPlanner});
    for (const field of ["metrics", "collectionsWithoutPageCount", "numRejectedPlans"]) {
        assert(
            !joinOptimizer.hasOwnProperty(field),
            field + " should be absent when internalEnableDetailedJoinExplain is off",
            {joinOptimizer},
        );
    }
    assert.eq([], getRejectedPlans(explain), {explain});
    const detailedExplain = explainWithDetailedJoinExplain(coll1, pipeline);
    const detailedQueryPlanner = getQueryPlanner(detailedExplain);
    assertJoinOptimizerMetrics(detailedQueryPlanner);
    // All three collections are small enough that their b-trees never split, so the storage engine
    // reports no approximate leaf page count for any of them.
    assert.eq(
        [coll1, coll2, coll3].map((coll) => coll.getFullName()).sort(),
        detailedQueryPlanner.joinOptimizer.collectionsWithoutPageCount,
        detailedQueryPlanner.joinOptimizer,
    );

    jsTest.log.info("Explain output", {explain});
    const winningPlan = getWinningPlanFromExplain(explain);
    const winningCost = getWinningPlanFromExplain(detailedExplain).costEstimate;
    const stages = getAllPlanStages(winningPlan);
    assert(stages.some(plannerStageIsJoinOptNode), "Expecting a join stage", {explain});

    for (const stage of stages) {
        // TODO SERVER-111913: Once we have estimates from single table nodes, we can extend this to
        // check other kinds of stages and test that numDocs/keys are reported in the output.
        if (plannerStageIsJoinOptNode(stage) || stage.stage.includes("COLLSCAN")) {
            assert(
                stage.hasOwnProperty("cardinalityEstimate"),
                "Cardinality estimate not found in stage",
                {stage, explain},
            );
            assert.gt(stage.cardinalityEstimate, 0, "Cardinality estimate is not greater than 0");
            assert(stage.hasOwnProperty("costEstimate"), "Cost estimate not found in stage", {
                stage,
                explain,
            });
            assert.gt(stage.costEstimate, 0, "Cost estimate is not greater than 0");
        }
    }

    const rejectedPlans = getRejectedPlans(detailedExplain);
    if (expectRejected) {
        assert.gt(rejectedPlans.length, 0);
    }
    for (const plan of rejectedPlans) {
        // All plans should use join optimization.
        assert(plan.usedJoinOptimization, "Join optimizer was not used as expected", {
            plan,
            explain,
        });

        // Should have CE.
        assert(
            plan.queryPlan.hasOwnProperty("cardinalityEstimate"),
            "Cardinality estimate not found in rejected plan",
            {plan, explain},
        );
        assert.gt(
            plan.queryPlan.cardinalityEstimate,
            0,
            "Cardinality estimate is not greater than 0",
        );

        // Should have cost.
        assert(
            plan.queryPlan.hasOwnProperty("costEstimate"),
            "Cost estimate not found in rejected plan",
            {plan, explain},
        );
        assert.gt(plan.queryPlan.costEstimate, 0, "Cost estimate is not greater than 0");

        // Should have a larger cost than the 'winning' plan.
        assert.gt(plan.queryPlan.costEstimate, winningCost, "Cost estimate <= winning plan cost!");
    }
}

assert.commandWorked(conn.adminCommand({setParameter: 1, internalEnableJoinOptimization: true}));

// This pipeline has three single-table predicates, where one collection has a supporting index and
// the other two do not.
const pipeline = [
    {$match: {d: {$gte: 0}}},
    {
        $lookup: {
            from: coll2.getName(),
            localField: "b",
            foreignField: "b",
            as: "coll2",
            pipeline: [{$match: {d: {$gte: 0}}}],
        },
    },
    {$unwind: "$coll2"},
    {
        $lookup: {
            from: coll3.getName(),
            localField: "c",
            foreignField: "c",
            as: "coll3",
            pipeline: [{$match: {d: {$gte: 0}}}],
        },
    },
    {$unwind: "$coll3"},
];

// No indexes.
runTest(pipeline, false /* expectRejected */);

// With indexes.
assert.commandWorked(coll2.createIndex({b: 1}));
assert.commandWorked(coll3.createIndex({c: 1}));
runTest(pipeline, true /* expectRejected */);

// Cache an all-NLJ plan, then let explain pick a cheaper winner and keep every plan of the final
// subset as rejected: the NLJ plan is the one rejected plan that explain reports as cached.
{
    const twoWayPipeline = pipeline.slice(0, 3);
    const options = {querySettings: {queryKnobs: {enableDetailedJoinExplain: true}}};
    assert.commandWorked(
        conn.adminCommand({
            setParameter: 1,
            internalEnableHashJoin: false,
            internalEnableIndexedNestedLoopJoin: false,
        }),
    );
    coll1.aggregate(twoWayPipeline, options).toArray();
    assert.commandWorked(
        conn.adminCommand({
            setParameter: 1,
            internalEnableHashJoin: true,
            internalEnableIndexedNestedLoopJoin: true,
            internalMinAllPlansEnumerationSubsetLevel: 0,
        }),
    );

    const explain = coll1.explain().aggregate(twoWayPipeline, options);
    assert.eq(false, getQueryPlanner(explain).winningPlan.isCached, {explain});
    const cachedPlans = getRejectedPlans(explain).filter((plan) => plan.isCached);
    assert.eq(1, cachedPlans.length, {explain});
    const cachedJoinStages = getAllPlanStages(cachedPlans[0].queryPlan).filter(
        plannerStageIsJoinOptNode,
    );
    assert.eq(
        [JoinOptStage.kNestedLoopJoin],
        cachedJoinStages.map((stage) => stage.stage),
        {explain},
    );

    assert.commandWorked(
        conn.adminCommand({setParameter: 1, internalMinAllPlansEnumerationSubsetLevel: 64}),
    );
    assert.commandWorked(conn.adminCommand({clearJoinPlanCache: 1}));
}

// Explain lists only the 10 cheapest rejected plans, cheapest first, and reports how many there are.
{
    assert.commandWorked(
        conn.adminCommand({setParameter: 1, internalMinAllPlansEnumerationSubsetLevel: 0}),
    );
    const explain = explainWithDetailedJoinExplain(coll1, pipeline);
    assert.gt(getQueryPlanner(explain).joinOptimizer.numRejectedPlans, 10, {explain});
    const costs = getRejectedPlans(explain).map((plan) => plan.queryPlan.costEstimate);
    assert.eq(10, costs.length, {explain});
    assert.eq(
        [...costs].sort((l, r) => l - r),
        costs,
        {explain},
    );
    assert.commandWorked(
        conn.adminCommand({setParameter: 1, internalMinAllPlansEnumerationSubsetLevel: 64}),
    );
}

// Test joinCostComponents explain output (enableDetailedJoinExplain query knob).
{
    // Verify that when the knob is OFF, joinCostComponents is absent (default behaviour).
    {
        const explain = coll1.explain().aggregate(pipeline);
        const joinStages = getAllPlanStages(getWinningPlanFromExplain(explain)).filter(
            plannerStageIsJoinOptNode,
        );
        assert.gt(joinStages.length, 0, "Expected join opt stages", {explain});
        for (const stage of joinStages) {
            assert(
                !stage.hasOwnProperty("joinCostComponents"),
                "joinCostComponents should be absent when knob is off",
                {stage},
            );
            assert(
                !stage.hasOwnProperty("joinSelectivityEstimates"),
                "joinSelectivityEstimates should be absent when knob is off",
                {stage},
            );
        }

        // We expect only non-join cost estimates to be present.
        const estimatedStages = getAllPlanStages(getWinningPlanFromExplain(explain)).filter(
            (stage) => stage.hasOwnProperty("costEstimate"),
        );
        assert.gt(estimatedStages.length, 0, "Expected estimated stages", {explain});
        for (const stage of estimatedStages) {
            assert(
                !stage.hasOwnProperty("joinCostComponents"),
                "joinCostComponents should be absent when knob is off",
                {stage},
            );
        }
    }

    // Verify that when the knob is ON, joinCostComponents and joinSelectivityEstimates are present
    // on every join opt stage. Enable the use of unique indexes for NDV estimation.
    const detailedExplain = {querySettings: {queryKnobs: {enableDetailedJoinExplain: true}}};
    assert.commandWorked(
        conn.adminCommand({
            setParameter: 1,
            internalEnableJoinOptimizationUseIndexUniqueness: true,
            internalQueryEnablePersistentNDVStats: true,
        }),
    );
    {
        // Basic case. Every RHS filter in 'pipeline' matches all 100 documents, so each INLJ stage must report exactly the RHS collection size for 'innerCardinalityBeforeJoinEstimate'.
        const explain = coll1.explain().aggregate(pipeline, detailedExplain);
        validateJoinCostComponents(
            explain,
            100 /* expectedInnerCardinalityBeforeJoinEstimate */,
            "Sampling" /* expectedNdvSource */,
        );
    }

    // Force INLJ so that every join stage is an INLJ and mackertLohmanCase is always present.
    const inljHint = {
        perSubsetLevelMode: [{level: NumberInt(0), mode: "CHEAPEST", hint: {method: "INLJ"}}],
    };
    const inljPipeline = [{$_internalJoinHint: inljHint}].concat(pipeline);
    {
        // Repeat with all INLJ nodes.
        const explain = coll1.explain().aggregate(inljPipeline, detailedExplain);
        validateJoinCostComponents(
            explain,
            100 /* expectedInnerCardinalityBeforeJoinEstimate */,
            "Sampling" /* expectedNdvSource */,
        );

        // Verify the semantics of 'innerCardinalityBeforeJoinEstimate' with a selective RHS predicate:
        // it must report the number of RHS docs matching the RHS's own predicates (50 of 100) and
        // not the whole RHS collection size.
        {
            const selectivePipeline = [{$_internalJoinHint: inljHint}].concat([
                {
                    $lookup: {
                        from: coll2.getName(),
                        localField: "a",
                        foreignField: "b",
                        as: "coll2",
                        pipeline: [{$match: {d: {$gte: 50}}}],
                    },
                },
                {$unwind: "$coll2"},
            ]);
            const explain = coll1.explain().aggregate(selectivePipeline, detailedExplain);
            // Now we have a filter, so 'innerCardinalityBeforeJoinEstimate' reports how many docs match the filter (50).
            validateJoinCostComponents(
                explain,
                50 /* expectedInnerCardinalityBeforeJoinEstimate */,
                "Sampling" /* expectedNdvSource */,
            );
        }
    }

    {
        // Now validate the HLL case.
        assert.commandWorked(
            db.runCommand({analyze: coll1.getName(), statType: "fieldStats", key: "b"}),
        );
        assert.commandWorked(
            db.runCommand({analyze: coll1.getName(), statType: "fieldStats", key: "c"}),
        );
        const explain = coll1.explain().aggregate(inljPipeline, detailedExplain);
        validateJoinCostComponents(
            explain,
            100 /* expectedInnerCardinalityBeforeJoinEstimate */,
            "HyperLogLog" /* expectedNdvSource */,
        );
    }

    {
        // Now validate the unique index source case. If available, it is prioritized over HLL.
        assert.commandWorked(coll1.createIndex({b: 1}, {unique: true}));
        assert.commandWorked(coll1.createIndex({c: 1}, {unique: true}));
        const explain = coll1.explain().aggregate(inljPipeline, detailedExplain);
        validateJoinCostComponents(
            explain,
            100 /* expectedInnerCardinalityBeforeJoinEstimate */,
            "Metadata" /* expectedNdvSource */,
        );
    }
}

// Test that 'collectionsWithoutPageCount' omits collections with an approximate leaf page count.
{
    // Insert enough data that the collection's b-tree splits into multiple leaf pages, then
    // checkpoint so the storage engine can report its leaf page count.
    const bigColl = db[jsTestName() + "_big"];
    const pad = "x".repeat(10 * 1024);
    assert.commandWorked(
        bigColl.insertMany(Array.from({length: 3000}, (_, i) => ({_id: i, a: i, pad: pad}))),
    );
    setNonArrayValidator(bigColl, ["a"]);
    assert.commandWorked(db.adminCommand({fsync: 1}));

    const explain = explainWithDetailedJoinExplain(coll1, [
        {$lookup: {from: bigColl.getName(), localField: "a", foreignField: "a", as: "big"}},
        {$unwind: "$big"},
    ]);
    assert.eq(
        [coll1.getFullName()],
        getQueryPlanner(explain).joinOptimizer.collectionsWithoutPageCount,
        {explain},
    );
}

MongoRunner.stopMongod(conn);
