/**
 * Tests the V3 explain output for queries which use SBE.
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {
    assertChosenRanker,
    ChosenRanker,
    getV3Plans,
    normalizeRunVarying,
} from "jstests/libs/query/analyze_plan.js";
import {
    assertDescending,
    assertWellFormedPlan,
    hasCostBasedGroup,
    hasMultiPlanGroup,
    kPlanPhaseGroups,
    stagesByNodeId,
    stageNames,
} from "jstests/libs/query/explain_v3_helpers.js";

const collName = jsTestName();
const coll = db[collName];
const foreignColl = db[`${collName}_foreign`];

function explainFind(filter, verbosity = "plannerStats") {
    return assert.commandWorked(
        db.runCommand({explain: {find: collName, filter: filter}, verbosity}),
    );
}

describe("V3 queryPlanner.plans array on the SBE engine", function () {
    let savedFrameworkControl;
    let savedYieldIterations;
    let savedYieldPeriodMS;

    before(function () {
        savedFrameworkControl = assert.commandWorked(
            db.adminCommand({getParameter: 1, internalQueryFrameworkControl: 1}),
        ).internalQueryFrameworkControl;
        assert.commandWorked(
            db.adminCommand({setParameter: 1, internalQueryFrameworkControl: "trySbeEngine"}),
        );

        // The execStats case below compares two separate invocations of the same query for deep
        // equality, so both must plan identically. Yields can throw off the counters so
        // effectively disable yielding with large enough iterations/periodMS.
        const savedYieldParams = assert.commandWorked(
            db.adminCommand({
                getParameter: 1,
                internalQueryExecYieldIterations: 1,
                internalQueryExecYieldPeriodMS: 1,
            }),
        );
        savedYieldIterations = savedYieldParams.internalQueryExecYieldIterations;
        savedYieldPeriodMS = savedYieldParams.internalQueryExecYieldPeriodMS;
        assert.commandWorked(
            db.adminCommand({
                setParameter: 1,
                internalQueryExecYieldIterations: 1000000000,
                internalQueryExecYieldPeriodMS: 1000000000,
            }),
        );

        coll.drop();
        const docs = [];
        for (let i = 0; i < 1000; ++i) {
            docs.push({_id: i, a: i % 100, b: i % 10});
        }
        assert.commandWorked(coll.insert(docs));
        assert.commandWorked(coll.createIndex({a: 1}));
        assert.commandWorked(coll.createIndex({b: 1}));
        foreignColl.drop();
        assert.commandWorked(foreignColl.insertOne({a: 0}));
        assert.commandWorked(foreignColl.createIndex({a: 1}));
    });

    after(function () {
        assert.commandWorked(
            db.adminCommand({
                setParameter: 1,
                internalQueryFrameworkControl: savedFrameworkControl,
                internalQueryExecYieldIterations: savedYieldIterations,
                internalQueryExecYieldPeriodMS: savedYieldPeriodMS,
            }),
        );
        coll.drop();
        foreignColl.drop();
    });

    // An SBE-lowered aggregation: $group is not supported by the classic engine's find path, so this
    // pipeline is guaranteed to run in SBE rather than silently falling back to classic.
    function explainSbeAgg(match, verbosity = "plannerStats") {
        return assert.commandWorked(
            db.runCommand({
                explain: {
                    aggregate: collName,
                    pipeline: [{$match: match}, {$group: {_id: "$a", c: {$sum: 1}}}],
                    cursor: {},
                },
                verbosity,
            }),
        );
    }

    it("multi-planned SBE query: trial groups, winner carries slotBasedPlan", function () {
        const explain = explainSbeAgg({a: {$gte: 0}, b: {$gte: 0}});
        assert.eq(explain.explainVersion, "3", {explain});
        const plans = getV3Plans(explain);
        assert.gte(plans.length, 2, {plans});

        // The default mixed ranker's capped trial produces results and decides without a resumed
        // phase, so each plan carries only 'multiPlanEstimateStats'.
        const phaseGroup = "multiPlanEstimateStats";
        const absentGroup = "multiPlanFinalizeStats";
        for (const plan of plans) {
            assertWellFormedPlan(plan);
            assert(plan.hasOwnProperty(phaseGroup), "expected " + phaseGroup, {plan});
            assert(!plan.hasOwnProperty(absentGroup), "unexpected " + absentGroup, {plan});
            assert(hasMultiPlanGroup(plan), "expected a per-node multiPlan group", {plan});
        }

        assert(plans[0].hasOwnProperty("slotBasedPlan"), "winner must carry slotBasedPlan", {
            plans,
        });
        assert(plans[0].slotBasedPlan.hasOwnProperty("stages"), "malformed slotBasedPlan", {plans});
        for (let i = 1; i < plans.length; ++i) {
            assert(
                !plans[i].hasOwnProperty("slotBasedPlan"),
                "only the winner may carry slotBasedPlan",
                {plans},
            );
        }

        // The multi-planner decided, so the plans after the winner are ordered by trial score,
        // descending.
        assertChosenRanker(explain, ChosenRanker.kMultiPlanning);
        assertDescending(
            plans.slice(1).map((plan) => plan[phaseGroup].score),
            "SBE score order",
        );
    });

    it("single-plan SBE query: one entry from its QuerySolution, no trial statistics", function () {
        const explain = explainSbeAgg({nonexistent: 1});
        const plans = getV3Plans(explain);
        assert.eq(plans.length, 1, {plans});
        assertWellFormedPlan(plans[0]);
        for (const group of kPlanPhaseGroups) {
            assert(!plans[0].hasOwnProperty(group), "unexpected plan-level phase group", {plans});
        }
        assert(!hasMultiPlanGroup(plans[0]), "unexpected multiPlan group", {plans});
        assert(plans[0].hasOwnProperty("slotBasedPlan"), "winner must carry slotBasedPlan", {
            plans,
        });
    });

    // plans[] describes the plans as ranked. With a pushed-down pipeline that is not the tree that
    // runs: the pipeline extends the plan upward after ranking, and lowering then rewrites it. The
    // two are reported separately, and 'executedPlanStages' is present only when they differ.
    it("plans[] holds the ranked tree; the winner carries the executed tree", function () {
        for (const {label, match} of [
            {label: "multi-planned", match: {a: {$gte: 0}, b: {$gte: 0}}},
            {label: "single-plan", match: {nonexistent: 1}},
        ]) {
            const plans = getV3Plans(explainSbeAgg(match));
            const context = {label, plans};

            // The pushed-down $group was never ranked, so it is not in the ranked tree.
            const ranked = stageNames(plans[0].planStages);
            assert(
                !ranked.includes("GROUP") && !ranked.includes("STREAMING_GROUP"),
                "$group must not appear in the ranked tree",
                context,
            );

            assert(
                plans[0].hasOwnProperty("executedPlanStages"),
                "winner must carry the executed tree when a pipeline was pushed down",
                context,
            );
            const executed = stageNames(plans[0].executedPlanStages);
            assert(
                executed.includes("GROUP") || executed.includes("STREAMING_GROUP"),
                "$group must appear in the executed tree",
                context,
            );

            // Only the winner: the plans after it were ranked and rejected, so none of them ran.
            for (let i = 1; i < plans.length; ++i) {
                assert(
                    !plans[i].hasOwnProperty("executedPlanStages"),
                    "only the winner may carry the executed tree",
                    context,
                );
            }

            // Node ids are assigned post-order, so extending the plan and rewriting it leave the
            // find part's ids untouched: the nodes the two trees share are correlatable by id.
            const rankedIds = stagesByNodeId(plans[0].planStages);
            const executedIds = stagesByNodeId(plans[0].executedPlanStages);
            const shared = Object.keys(rankedIds).filter((s) => s in executedIds);
            assert.gt(shared.length, 0, "expected the two trees to share a node", context);
            for (const stage of shared) {
                assert.eq(
                    rankedIds[stage],
                    executedIds[stage],
                    `planNodeId disagrees between the ranked and executed tree for ${stage}`,
                    context,
                );
            }
        }
    });

    it("no executed tree when the plan that ran is the plan that was ranked", function () {
        // Nothing is pushed down for a plain find, so there is only one tree to report.
        const plans = getV3Plans(explainFind({a: {$gte: 0}, b: {$gte: 0}}));
        for (const plan of plans) {
            assert(
                !plan.hasOwnProperty("executedPlanStages"),
                "executedPlanStages must be absent when it would duplicate planStages",
                {plans},
            );
        }
    });

    function lookupCommand(match) {
        return {
            aggregate: collName,
            pipeline: [
                {$match: match},
                {
                    $lookup: {
                        from: foreignColl.getName(),
                        localField: "a",
                        foreignField: "a",
                        as: "joined",
                    },
                },
            ],
            cursor: {},
        };
    }

    function withServerParameter(name, value, test) {
        const {was} = assert.commandWorked(db.adminCommand({setParameter: 1, [name]: value}));
        try {
            return test();
        } finally {
            assert.commandWorked(db.adminCommand({setParameter: 1, [name]: was}));
        }
    }

    const planForcing = "internalQueryAllowForcedPlanByHash";
    const singleSolutionTrial = "internalQueryPlannerUseMultiplannerForSingleSolutions";

    function explainLookup(command, verbosity = "plannerStats") {
        return assert.commandWorked(db.runCommand({explain: command, verbosity}));
    }

    function getLookupPlans(explain, expectedCount) {
        const plans = getV3Plans(explain);
        assert.eq(plans.length, expectedCount, {plans});
        assert.eq(plans[0].executedPlanStages?.stage, "EQ_LOOKUP", {plans});
        return plans;
    }

    function assertReplayableLookupHash(command, winner) {
        const hash = winner.solutionHashUnstable;
        assert.neq(hash, undefined, "missing winner hash", {winner});
        const [forcedWinner] = getLookupPlans(
            explainLookup({...command, forcedPlanSolutionHash: hash}),
            1,
        );
        assert.eq(String(forcedWinner.solutionHashUnstable), String(hash), {winner, forcedWinner});
    }

    const multiPlanMatch = {a: {$gte: 0}, b: {$gte: 0}};
    it("reports a replayable V3 winner hash after $lookup pushdown", function () {
        withServerParameter(planForcing, true, () => {
            for (const {match, expectedPlans} of [
                {match: {nonexistent: 1}, expectedPlans: 1},
                {match: multiPlanMatch, expectedPlans: 2},
            ]) {
                const command = lookupCommand(match);
                const [winner] = getLookupPlans(explainLookup(command), expectedPlans);
                assertReplayableLookupHash(command, winner);
            }
        });
    });

    for (const {label, match, expectedPlans} of [
        {label: "single-plan", match: {a: {$gte: 0}}, expectedPlans: 1},
        {label: "multi-planned", match: multiPlanMatch, expectedPlans: 2},
    ]) {
        it(`identifies a cached ${label} $lookup winner with plan forcing disabled`, function () {
            withServerParameter(planForcing, false, () => {
                const command = lookupCommand(match);
                const cache = coll.getPlanCache();
                cache.clear();
                try {
                    // Force a trial even for a single candidate so it can populate the cache.
                    withServerParameter(singleSolutionTrial, true, () => {
                        for (let i = 0; i < 2; ++i) {
                            assert.eq(coll.aggregate(command.pipeline).itcount(), 1000);
                        }
                    });
                    const explain = withServerParameter(singleSolutionTrial, false, () =>
                        explainLookup(command),
                    );
                    const {planCacheKey} = explain.queryPlanner;
                    const activeEntries = cache.list([{$match: {planCacheKey, isActive: true}}]);
                    assert.eq(activeEntries.length, 1, "expected an active cache entry", {explain});

                    const [winner] = getLookupPlans(explain, expectedPlans);
                    assert.eq(hasMultiPlanGroup(winner), expectedPlans > 1, {winner});
                    assert.eq(winner.isCached, true, {winner});
                    assert.eq(winner.solutionHashUnstable, undefined, {winner});
                    assert.eq(explain.queryPlanner.ceSamplingMetadata, undefined, {explain});

                    const legacy = explainLookup(command, "queryPlanner");
                    assert.eq(legacy.queryPlanner.winningPlan.isCached, true, {legacy});
                } finally {
                    cache.clear();
                }
            });
        });
    }

    it("reports a replayable hash when plan forcing is enabled during execution", function () {
        withServerParameter(planForcing, false, () => {
            // Use a single collection-scan candidate so the first yield is in execution, not
            // multi-planning. The unindexed predicate matches every document.
            const command = lookupCommand({nonexistent: {$exists: false}});
            withServerParameter("internalQueryExecYieldIterations", 1, () => {
                const pause = configureFailPoint(db, "setYieldAllLocksHang", {
                    namespace: coll.getFullName(),
                });
                const worker = new Thread(
                    function (host, dbName, explainCommand) {
                        return new Mongo(host).getDB(dbName).runCommand(explainCommand);
                    },
                    db.getMongo().host,
                    db.getName(),
                    {explain: command, verbosity: "execStats"},
                );
                worker.start();
                try {
                    pause.wait();
                    assert.commandWorked(db.adminCommand({setParameter: 1, [planForcing]: true}));
                } finally {
                    pause.off();
                    worker.join();
                }

                const [winner] = getLookupPlans(assert.commandWorked(worker.returnData()), 1);
                assertReplayableLookupHash(command, winner);
            });
        });
    });

    it("Warn if the SBE plan is too large to include", function () {
        const original = assert.commandWorked(
            db.adminCommand({getParameter: 1, internalQueryExplainSizeThresholdBytes: 1}),
        ).internalQueryExplainSizeThresholdBytes;
        assert.commandWorked(
            db.adminCommand({setParameter: 1, internalQueryExplainSizeThresholdBytes: 10}),
        );
        try {
            const plans = getV3Plans(explainSbeAgg({a: {$gte: 0}, b: {$gte: 0}}));
            assert(
                !plans[0].hasOwnProperty("slotBasedPlan"),
                "slotBasedPlan should not fit in the budget",
                {plans},
            );
            assert.eq(
                plans[0].warning,
                "slotBasedPlan exceeded BSON size limit for explain",
                "expected the plan-level size warning",
                {plans},
            );
        } finally {
            assert.commandWorked(
                db.adminCommand({
                    setParameter: 1,
                    internalQueryExplainSizeThresholdBytes: original,
                }),
            );
        }
    });

    it("plannerChoice on SBE withholds every statistic", function () {
        const plans = getV3Plans(explainSbeAgg({a: {$gte: 0}, b: {$gte: 0}}, "plannerChoice"));
        assert.gte(plans.length, 2, {plans});
        for (const plan of plans) {
            assertWellFormedPlan(plan);
            for (const group of kPlanPhaseGroups) {
                assert(!plan.hasOwnProperty(group), "unexpected plan-level phase group", {plan});
            }
            assert(!hasMultiPlanGroup(plan), "unexpected multiPlan group", {plan});
            assert(!hasCostBasedGroup(plan), "unexpected costBased group", {plan});
        }
    });

    it("execStats on SBE renders the same plans[] as plannerStats", function () {
        const filter = {a: {$gte: 0}, b: {$gte: 0}};
        const plannerStats = explainSbeAgg(filter, "plannerStats");
        const execStats = explainSbeAgg(filter, "execStats");

        // The plans[] array in the queryPlanner section must be identical regardless of whether
        // the verbosity requires runtime execution stats.
        assert.docEq(
            normalizeRunVarying(plannerStats.queryPlanner),
            normalizeRunVarying(execStats.queryPlanner),
            "queryPlanner must be identical between plannerStats and execStats",
        );

        assert(execStats.hasOwnProperty("executionStats"), "missing executionStats", {execStats});
        assert(
            !execStats.executionStats.hasOwnProperty("allPlansExecution"),
            "unexpected allPlansExecution",
            {execStats},
        );
    });
});
