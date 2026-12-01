/**
 * End to end tests for the main components of the join replanning process: recording a baseline
 * from a plan's first execution, deciding from that baseline whether the plan is eligible to be
 * cached, and checking a plan recovered from the cache against its baseline before serving it.
 *
 * @tags: [
 *   requires_fcv_91,
 *   requires_sbe,
 *   requires_profiling,
 * ]
 */

import {assertArrayEq} from "jstests/aggregation/extras/utils.js";
import {getLatestProfilerEntry} from "jstests/libs/profiler.js";
import {after, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {assertAllJoinsUseMethod, setNonArrayValidator} from "jstests/libs/query/join_utils.js";
import {runWithKnobs} from "jstests/libs/query/knob_utils.js";

// Shared by every describe below: one mongod, the base/foreign collections, and the join pipeline.
before(function () {
    this.conn = MongoRunner.runMongod({
        setParameter: {
            featureFlagQueryTypeInference: true,
            internalEnableJoinOptimization: true,
            internalEnableJoinPlanCache: true,
            // Pinned: the drift scenario's growth factor is sized against this value.
            internalQueryJoinPlanCacheReplanRatio: 2,
        },
    });

    const db = this.conn.getDB(jsTestName());
    this.db = db;
    this.baseColl = db[jsTestName()];
    this.foreignColl = db[jsTestName() + "_a"];

    const baseDocs = [];
    const foreignDocs = [];
    for (let i = 0; i < 100; ++i) {
        baseDocs.push({a: i, b: i % 2});
        foreignDocs.push({b: i % 2, c: "c" + i});
    }
    assert.commandWorked(this.baseColl.insertMany(baseDocs));
    assert.commandWorked(this.foreignColl.insertMany(foreignDocs));
    setNonArrayValidator(this.baseColl, ["a", "b"]);
    setNonArrayValidator(this.foreignColl, ["b", "c"]);

    // 9 base documents (a in 91..99) each match 50 foreign documents.
    this.pipeline = [
        {$match: {a: {$gt: 90}}},
        {
            $lookup: {
                from: this.foreignColl.getName(),
                localField: "b",
                foreignField: "b",
                as: "foreignColl",
            },
        },
        {$unwind: "$foreignColl"},
    ];
});

after(function () {
    MongoRunner.stopMongod(this.conn);
});

beforeEach(function () {
    assert.commandWorked(this.db.adminCommand({clearJoinPlanCache: 1}));
});

function entries(db) {
    return db
        .getSiblingDB("admin")
        .aggregate([{$joinPlanCacheStats: {}}])
        .toArray();
}

function joinMetrics(db) {
    return db.serverStatus().metrics.query.planCache.join;
}

function suffixLoweringMetrics(db) {
    const {numSuffixSourcesPushedToSbe, numResidualClassicSources} =
        db.serverStatus().metrics.query.joinOptimization;
    return {pushedToSbe: numSuffixSourcesPushedToSbe, residualClassic: numResidualClassicSources};
}

// Runs 'fn' and returns its result with the suffix lowering counters it incremented.
function withSuffixLoweringDelta(db, fn) {
    const before = suffixLoweringMetrics(db);
    const result = fn();
    const after = suffixLoweringMetrics(db);
    return {
        result,
        pushedToSbe: after.pushedToSbe - before.pushedToSbe,
        residualClassic: after.residualClassic - before.residualClassic,
    };
}

// Grows both join collections by 'growthFactor' and returns a function that undoes it. The extra
// base documents fail the pipeline's $match, so the results only grow with the foreign side.
function growJoinCollections(test, growthFactor) {
    const extraForeign = [];
    const extraBase = [];
    for (let i = 0; i < 100 * (growthFactor - 1); ++i) {
        extraForeign.push({b: i % 2, c: "extra" + i});
        extraBase.push({a: -1, b: i % 2});
    }
    assert.commandWorked(test.foreignColl.insertMany(extraForeign));
    assert.commandWorked(test.baseColl.insertMany(extraBase));
    return () => {
        assert.commandWorked(test.foreignColl.deleteMany({c: /^extra/}));
        assert.commandWorked(test.baseColl.deleteMany({a: -1}));
    };
}

describe("baseline and cache eligibility", function () {
    it("records a baseline and correctly reports a baseline for cache-eligible queries", function () {
        // baselineOverThreshold metric should not increment; capture before the query runs.
        const baselineOverThresholdBefore = joinMetrics(this.db).baselineOverThreshold;

        const cursor = this.baseColl.aggregate(this.pipeline);
        assert.eq(450, cursor.toArray().length);

        const stats = entries(this.db);
        assert.eq(1, stats.length, "expected exactly one cache entry", {stats});
        const baseline = stats[0].baseline;
        assert(baseline !== undefined, "cache entry missing baseline", {stats});
        assert.gt(baseline.numReads + baseline.numIntermediateRows, 0, {baseline});
        assert.eq(baseline.spilled, false, {baseline});

        assert.eq(joinMetrics(this.db).baselineOverThreshold, baselineOverThresholdBefore, {
            baselineOverThresholdBefore,
        });
    });

    it("records a baseline independently of the request's batch size", function () {
        // The baseline is recorded from a fixed window of documents, unaffected by the request's
        // batch size: batchSize: 0 gives the client an empty first batch, but the baseline run
        // still executes the full window.
        const cursor = this.baseColl.aggregate(this.pipeline, {cursor: {batchSize: 0}});
        assert.eq(450, cursor.toArray().length);

        const stats = entries(this.db);
        assert.eq(1, stats.length, "expected exactly one cache entry", {stats});
        const baseline = stats[0].baseline;
        assert(baseline !== undefined, "cache entry missing baseline", {stats});
        assert.gt(baseline.numReads + baseline.numIntermediateRows, 0, {baseline});
        assert.eq(baseline.spilled, false, {baseline});
    });

    it("does not cache a plan whose baseline exceeds the gate", function () {
        runWithKnobs(
            this.db,
            () => {
                const baselineOverThresholdBefore = joinMetrics(this.db).baselineOverThreshold;
                assert.eq(450, this.baseColl.aggregate(this.pipeline).toArray().length);
                assert.eq(0, entries(this.db).length, "expected no cache entry");
                assert.gt(joinMetrics(this.db).baselineOverThreshold, baselineOverThresholdBefore, {
                    baselineOverThresholdBefore,
                });
            },
            // Set small threshold so the baseline trips the cache-eligibility check.
            {internalQueryJoinPlanCacheMaxReadsAndIntermediateRows: 1},
        );
    });

    it("does not cache a plan whose baseline trial hits the stash byte cap", function () {
        runWithKnobs(
            this.db,
            () => {
                const before = joinMetrics(this.db).baselineOverStashMemoryLimit;
                assert.eq(450, this.baseColl.aggregate(this.pipeline).toArray().length);
                assert.eq(0, entries(this.db).length, "expected no cache entry");
                assert.eq(joinMetrics(this.db).baselineOverStashMemoryLimit, before + 1, {before});
            },
            // Small enough that the first few results fill the stash.
            {internalQuerySBEPlanEvaluationMaxMemoryBytes: 1024},
        );
    });

    it("records a spilled baseline when the join spills to disk", function () {
        runWithKnobs(
            this.db,
            () => {
                // Force a hash join: only HJ spills. The 1-byte threshold makes the first build
                // row exceed the limit and spill.
                const aggOptions = {
                    querySettings: {
                        queryKnobs: {
                            enableNestedLoopJoin: false,
                            enableIndexedNestedLoopJoin: false,
                        },
                    },
                };
                assertAllJoinsUseMethod(
                    this.baseColl.explain().aggregate(this.pipeline, aggOptions),
                    "HJ",
                );

                assert.eq(450, this.baseColl.aggregate(this.pipeline, aggOptions).toArray().length);

                const stats = entries(this.db);
                assert.eq(1, stats.length, "expected exactly one cache entry", {stats});
                assert.eq(stats[0].baseline.spilled, true, "expected a spilled baseline", {stats});
            },
            // Small threshold so the first build row must spill.
            {internalQuerySlotBasedExecutionHashJoinApproxMemoryUseInBytesBeforeSpill: 1},
        );
    });

    it("fails the query instead of returning partial results when the trial fails due to disallowed disk use", function () {
        runWithKnobs(
            this.db,
            () => {
                // A hash join that must spill errors out when disk use is disallowed.
                const aggOptions = {
                    querySettings: {
                        queryKnobs: {
                            enableNestedLoopJoin: false,
                            enableIndexedNestedLoopJoin: false,
                        },
                    },
                };
                assertAllJoinsUseMethod(
                    this.baseColl.explain().aggregate(this.pipeline, aggOptions),
                    "HJ",
                );
                assert.throwsWithCode(
                    () =>
                        this.baseColl
                            .aggregate(this.pipeline, {allowDiskUse: false, ...aggOptions})
                            .toArray(),
                    ErrorCodes.QueryExceededMemoryLimitNoDiskUseAllowed,
                );
                assert.eq(0, entries(this.db).length, "expected no cache entry");
            },
            // Small threshold so the first build row must spill.
            {internalQuerySlotBasedExecutionHashJoinApproxMemoryUseInBytesBeforeSpill: 1},
        );
    });

    it("reports usedJoinOptimization for a plan that ran a baseline trial", function () {
        const comment = "baseline_used_join_optimization";
        const previousProfilingLevel = assert.commandWorked(this.db.setProfilingLevel(2)).was;
        try {
            assert.eq(450, this.baseColl.aggregate(this.pipeline, {comment}).toArray().length);
        } finally {
            assert.commandWorked(this.db.setProfilingLevel(previousProfilingLevel));
        }
        assert.eq(1, entries(this.db).length, "expected the plan to be cached");

        const entry = getLatestProfilerEntry(this.db, {"command.comment": comment});
        assert.eq(true, entry.usedJoinOptimization, {entry});
    });

    it("returns complete results when the result set is larger than the trial window", function () {
        // Small batches make the client pull results both from the trial and from the plan.
        const actual = this.baseColl.aggregate(this.pipeline, {cursor: {batchSize: 7}}).toArray();
        assert.eq(1, entries(this.db).length, "expected the plan to be cached");

        const expected = runWithKnobs(
            this.db,
            () => this.baseColl.aggregate(this.pipeline).toArray(),
            {internalEnableJoinPlanCache: false},
        );
        assert.gt(expected.length, 101, "result set must exceed the trial window");
        assertArrayEq({actual, expected});
    });
});

describe("replanning on a cache hit", function () {
    // Runs the pipeline once so the winning plan is cached, and returns its recorded baseline.
    function primeCache(coll, pipeline) {
        coll.aggregate(pipeline).toArray();
        const stats = entries(coll.getDB());
        assert.eq(1, stats.length, "expected the first run to cache a plan", {stats});
        assert(stats[0].baseline !== undefined, "cache entry missing baseline", {stats});
        return stats[0].baseline;
    }

    it("replans and returns correct results when the trial budget is breached", function () {
        primeCache(this.baseColl, this.pipeline);

        runWithKnobs(
            this.db,
            () => {
                const replansBefore = joinMetrics(this.db).replans;

                // The forced breach evicts the entry mid-trial. The query must fall back to full
                // optimization and still return the correct results.
                assert.eq(450, this.baseColl.aggregate(this.pipeline).toArray().length);
                assert.gt(joinMetrics(this.db).replans, replansBefore, {replansBefore});

                // Re-optimizing re-cached the plan.
                assert.eq(1, entries(this.db).length, "expected the replanned plan to be cached");
            },
            {},
            {joinPlanCacheTrialForceBreach: "alwaysOn"},
        );
    });

    it("replans when the cached plan starts spilling", function () {
        runWithKnobs(
            this.db,
            () => {
                // Prime with a comfortable memory limit so the baseline records no spill.
                assertAllJoinsUseMethod(this.baseColl.explain().aggregate(this.pipeline), "HJ");
                const baseline = primeCache(this.baseColl, this.pipeline);
                assert.eq(false, baseline.spilled, {baseline});

                // Now make the same plan spill. A plan that did not spill when it was cached is not
                // allowed to spill on a hit, so the trial breaches and the entry is evicted.
                runWithKnobs(
                    this.db,
                    () => {
                        const replansBefore = joinMetrics(this.db).replans;
                        assert.eq(450, this.baseColl.aggregate(this.pipeline).toArray().length);
                        assert.gt(joinMetrics(this.db).replans, replansBefore, {replansBefore});
                    },
                    {
                        internalQuerySlotBasedExecutionHashJoinApproxMemoryUseInBytesBeforeSpill: 1,
                    },
                );
            },
            {internalEnableNestedLoopJoin: false, internalEnableIndexedNestedLoopJoin: false},
        );
    });

    it("replans when data drift inflates the cached plan's work", function () {
        primeCache(this.baseColl, this.pipeline);

        // Grow both collections 4x, past the 2x trial budget, so the hash join's build side
        // reads more than the budget whichever collection it builds on.
        const kGrowthFactor = 4;
        const undoGrowth = growJoinCollections(this, kGrowthFactor);
        try {
            const replansBefore = joinMetrics(this.db).replans;
            // 9 base documents each match 50 * kGrowthFactor foreign documents now.
            assert.eq(450 * kGrowthFactor, this.baseColl.aggregate(this.pipeline).toArray().length);
            assert.gt(joinMetrics(this.db).replans, replansBefore, {replansBefore});
        } finally {
            undoGrowth();
        }
    });
});

describe("replanning on a cache hit with a pipeline suffix", function () {
    // Runs 'pipeline' with the cache off for the expected results, then once more to cache it.
    // Returns the expected results and the suffix lowering counters of the caching run.
    function expectedAndPrime(test, pipeline) {
        const expected = runWithKnobs(test.db, () => test.baseColl.aggregate(pipeline).toArray(), {
            internalEnableJoinPlanCache: false,
        });
        const prime = withSuffixLoweringDelta(test.db, () =>
            test.baseColl.aggregate(pipeline).toArray(),
        );
        assertArrayEq({actual: prime.result, expected});
        assert.eq(1, entries(test.db).length, "expected the first run to cache a plan");
        return {expected, prime};
    }

    // Forces the next run's cache-hit trial to breach, then returns that run's results and the
    // suffix lowering counters it incremented.
    function runWithForcedReplan(test, pipeline) {
        return runWithKnobs(
            test.db,
            () => {
                const replansBefore = joinMetrics(test.db).replans;
                const run = withSuffixLoweringDelta(test.db, () =>
                    test.baseColl.aggregate(pipeline).toArray(),
                );
                assert.gt(joinMetrics(test.db).replans, replansBefore, {replansBefore});
                return run;
            },
            {},
            {joinPlanCacheTrialForceBreach: "alwaysOn"},
        );
    }

    // The replan's pushdown, not the abandoned hit's, must determine the recorded counters.
    function assertSameSuffixLowering(replan, prime) {
        assert.eq(replan.pushedToSbe, prime.pushedToSbe, {replan, prime});
        assert.eq(replan.residualClassic, prime.residualClassic, {replan, prime});
    }

    it("returns correct results for a fully SBE-eligible suffix", function () {
        const pipeline = [...this.pipeline, {$group: {_id: "$foreignColl.c", n: {$sum: 1}}}];
        const {expected, prime} = expectedAndPrime(this, pipeline);
        assert.gt(prime.pushedToSbe, 0, {prime});

        const replan = runWithForcedReplan(this, pipeline);
        assertArrayEq({actual: replan.result, expected});
        assertSameSuffixLowering(replan, prime);
    });

    it("returns correct results for a partially SBE-eligible suffix", function () {
        // '$_internalInhibitOptimization' is not SBE-eligible, so it and the '$sort' stay in classic.
        const pipeline = [
            ...this.pipeline,
            {$group: {_id: "$foreignColl.c", n: {$sum: 1}}},
            {$_internalInhibitOptimization: {}},
            {$sort: {_id: 1}},
        ];
        const {expected, prime} = expectedAndPrime(this, pipeline);
        assert.gt(prime.pushedToSbe, 0, {prime});
        assert.gt(prime.residualClassic, 0, {prime});

        const replan = runWithForcedReplan(this, pipeline);
        assert.eq(replan.result, expected);
        assertSameSuffixLowering(replan, prime);
    });

    it("returns correct results when data drift breaches the trial of a plan with a suffix", function () {
        const pipeline = [...this.pipeline, {$group: {_id: "$foreignColl.c", n: {$sum: 1}}}];
        expectedAndPrime(this, pipeline);

        // Grown past the 2x trial budget, as in the drift test above.
        const undoGrowth = growJoinCollections(this, 4);
        try {
            const expected = runWithKnobs(
                this.db,
                () => this.baseColl.aggregate(pipeline).toArray(),
                {
                    internalEnableJoinPlanCache: false,
                },
            );
            const replansBefore = joinMetrics(this.db).replans;
            assertArrayEq({actual: this.baseColl.aggregate(pipeline).toArray(), expected});
            assert.gt(joinMetrics(this.db).replans, replansBefore, {replansBefore});
        } finally {
            undoGrowth();
        }
    });

    it("returns correct results for a suffix $lookup on a collection outside the join graph", function () {
        const otherColl = this.db[jsTestName() + "_other"];
        const otherDocs = [];
        for (let i = 0; i < 100; ++i) {
            otherDocs.push({c: "c" + i, d: i});
        }
        assert.commandWorked(otherColl.insertMany(otherDocs));
        try {
            // A $lookup without an $unwind is not join-eligible, so it stays in the suffix.
            const pipeline = [
                ...this.pipeline,
                {
                    $lookup: {
                        from: otherColl.getName(),
                        localField: "foreignColl.c",
                        foreignField: "c",
                        as: "other",
                    },
                },
                {$project: {_id: 0, a: 1, c: "$foreignColl.c", d: "$other.d"}},
            ];
            const {expected} = expectedAndPrime(this, pipeline);

            const hitsBefore = joinMetrics(this.db).hits;
            assertArrayEq({actual: this.baseColl.aggregate(pipeline).toArray(), expected});
            assert.eq(joinMetrics(this.db).hits, hitsBefore + 1, {hitsBefore});

            assertArrayEq({actual: runWithForcedReplan(this, pipeline).result, expected});
        } finally {
            assert(otherColl.drop());
        }
    });
});

describe("replanning on a cache hit that moves the base node", function () {
    before(function () {
        this.flipBase = this.db[jsTestName() + "_flip_base"];
        this.flipForeign = this.db[jsTestName() + "_flip_foreign"];
        this.flipPipeline = [
            {$match: {a: {$gt: 90}}},
            {
                $lookup: {
                    from: this.flipForeign.getName(),
                    localField: "b",
                    foreignField: "b",
                    as: "f",
                },
            },
            {$unwind: "$f"},
            {$group: {_id: "$f.c", n: {$sum: 1}}},
        ];
    });

    after(function () {
        assert(this.flipBase.drop());
        assert(this.flipForeign.drop());
    });

    it("returns correct results when the replanned plan has a different base node", function () {
        // Few base matches against a large foreign collection: the base collection leads the plan.
        const baseDocs = [];
        for (let i = 0; i < 100; ++i) {
            baseDocs.push({a: i, b: i % 2});
        }
        const foreignDocs = [];
        for (let i = 0; i < 2000; ++i) {
            foreignDocs.push({b: i % 2, c: "c" + (i % 50)});
        }
        assert.commandWorked(this.flipBase.insertMany(baseDocs));
        assert.commandWorked(this.flipForeign.insertMany(foreignDocs));
        setNonArrayValidator(this.flipBase, ["a", "b"]);
        setNonArrayValidator(this.flipForeign, ["b", "c"]);

        this.flipBase.aggregate(this.flipPipeline).toArray();
        const primed = entries(this.db);
        assert.eq(1, primed.length, {primed});

        // Many base matches against a tiny foreign collection: the foreign collection now leads.
        const moreBase = [];
        for (let i = 0; i < 2000; ++i) {
            moreBase.push({a: 95, b: i % 2});
        }
        assert.commandWorked(this.flipBase.insertMany(moreBase));
        assert.commandWorked(this.flipForeign.deleteMany({c: {$ne: "c0"}}));

        const expected = runWithKnobs(
            this.db,
            () => this.flipBase.aggregate(this.flipPipeline).toArray(),
            {
                internalEnableJoinPlanCache: false,
            },
        );
        runWithKnobs(
            this.db,
            () => {
                const replansBefore = joinMetrics(this.db).replans;
                assertArrayEq({
                    actual: this.flipBase.aggregate(this.flipPipeline).toArray(),
                    expected,
                });
                assert.gt(joinMetrics(this.db).replans, replansBefore, {replansBefore});
            },
            {},
            {joinPlanCacheTrialForceBreach: "alwaysOn"},
        );

        const replanned = entries(this.db);
        assert.eq(1, replanned.length, {replanned});
        assert.neq(
            primed[0].baseNode,
            replanned[0].baseNode,
            "expected the replan to move the base node",
            {
                primed,
                replanned,
            },
        );
    });
});
