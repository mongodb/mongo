/**
 * Verifies that join optimization respects query settings 'indexHints'. An indexed nested loop join
 * only probes hinted indexes. When no hinted index can be probed or answer a filter, the plan uses
 * collection scans without INLJ, and a forced INLJ is rejected. With 'notablescan', join
 * optimization bails out when the hints leave a collection with no access path, and a '.hint()'
 * still makes join optimization bail out.
 *
 * @tags: [
 *   requires_fcv_91,
 *   requires_sbe,
 * ]
 */

import {assertArrayEq} from "jstests/aggregation/extras/utils.js";
import {
    getAllPlanStages,
    getPlanStages,
    getWinningPlanFromExplain,
} from "jstests/libs/query/analyze_plan.js";
import {
    joinOptUsed,
    JoinOptStage,
    usedIndexedNestLoopJoinEmbedding,
} from "jstests/libs/query/join_utils.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";

function indexNamesUsed(explain) {
    return new Set(
        getAllPlanStages(getWinningPlanFromExplain(explain))
            .filter((s) => s.indexName)
            .map((s) => s.indexName),
    );
}

function probedIndexNames(explain) {
    return getPlanStages(getWinningPlanFromExplain(explain), JoinOptStage.kIndexProbe).map(
        (s) => s.indexName,
    );
}

function usesCollScan(explain) {
    return getPlanStages(getWinningPlanFromExplain(explain), "COLLSCAN").length > 0;
}

// Query knobs that leave INLJ as the only enabled join method.
const kForceInlj = {enableHashJoin: false, enableNestedLoopJoin: false};
const kNoTableScan = {noTableScan: true};

describe("join optimization with query settings indexHints", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({
            setParameter: {internalEnableJoinOptimization: true},
        });

        this.db = this.conn.getDB(jsTestName());
        this.base = this.db[jsTestName() + "_base"];
        this.foreign = this.db[jsTestName() + "_foreign"];

        const kNumBase = 200;
        const kNumForeign = 5000;
        const kBaseIndexes = {
            k_1: {k: 1},
        };
        const kForeignIndexes = {
            fk_1: {fk: 1},
            fk_1_x_1: {fk: 1, x: 1},
            c_1: {c: 1},
        };

        assert.commandWorked(
            this.base.insertMany(
                Array.from({length: kNumBase}, (_, i) => ({
                    _id: i,
                    k: i,
                })),
            ),
        );
        assert.commandWorked(
            this.foreign.insertMany(
                Array.from({length: kNumForeign}, (_, i) => ({
                    _id: i,
                    fk: i % kNumBase,
                    x: i % 11,
                    c: i % 1000,
                })),
            ),
        );
        for (const [name, keyPattern] of Object.entries(kBaseIndexes)) {
            assert.commandWorked(this.base.createIndex(keyPattern, {name}));
        }
        for (const [name, keyPattern] of Object.entries(kForeignIndexes)) {
            assert.commandWorked(this.foreign.createIndex(keyPattern, {name}));
        }
        // Flush to disk so the optimizer sees stable collection sizes and picks the same join
        // method on every run.
        assert.commandWorked(this.db.adminCommand({fsync: 1}));

        // Strong INLJ candidate: small number of base documents joined to the large foreign
        // collection on an indexed field.
        this.joinPipeline = [
            {$match: {k: {$lt: 5}}},
            {
                $lookup: {
                    from: this.foreign.getName(),
                    localField: "k",
                    foreignField: "fk",
                    as: "f",
                },
            },
            {$unwind: "$f"},
        ];

        this.hintsFor = (coll, allowedIndexes) => ({
            ns: {db: coll.getDB().getName(), coll: coll.getName()},
            allowedIndexes,
        });
        this.settings = ({hints = [], knobs} = {}) => ({
            indexHints: hints,
            ...(knobs && {queryKnobs: knobs}),
        });

        const aggOptions = (querySettings) => (querySettings ? {querySettings} : {});
        this.explain = (pipeline, querySettings) =>
            this.base.explain().aggregate(pipeline, aggOptions(querySettings));
        this.results = (pipeline, querySettings) =>
            this.base.aggregate(pipeline, aggOptions(querySettings)).toArray();
    });

    after(function () {
        MongoRunner.stopMongod(this.conn);
    });

    describe("INLJ", function () {
        it("only probes the hinted index", function () {
            const expected = this.results(this.joinPipeline);

            // INLJ picks the candidate index with the fewest fields (see
            // bestIndexSatisfyingJoinPredicates), so without hints, 'fk_1' wins over 'fk_1_x_1'.
            const unhinted = this.settings({knobs: kForceInlj});
            const unhintedExplain = this.explain(this.joinPipeline, unhinted);
            assert(joinOptUsed(unhintedExplain), "expected join optimization", {unhintedExplain});
            assert(usedIndexedNestLoopJoinEmbedding(unhintedExplain), "expected an INLJ", {
                unhintedExplain,
            });
            assert.eq(
                probedIndexNames(unhintedExplain),
                ["fk_1"],
                "expected 'fk_1' to be probed without hints",
            );

            // Hinting 'fk_1_x_1' excludes 'fk_1', so the hinted index is probed instead.
            const hinted = this.settings({
                hints: [this.hintsFor(this.foreign, [{fk: 1, x: 1}])],
                knobs: kForceInlj,
            });
            const hintedExplain = this.explain(this.joinPipeline, hinted);
            assert(joinOptUsed(hintedExplain), "expected join optimization", {hintedExplain});
            assert(usedIndexedNestLoopJoinEmbedding(hintedExplain), "expected an INLJ", {
                hintedExplain,
            });
            assert.eq(
                probedIndexNames(hintedExplain),
                ["fk_1_x_1"],
                "expected only the hinted index to be probed",
            );
            assertArrayEq({actual: this.results(this.joinPipeline, hinted), expected});
        });

        it("uses collection scans and no INLJ when no hinted index can be probed or answer a filter", function () {
            const expected = this.results(this.joinPipeline);
            // The base side's filter (k < 5) has no allowed index to answer it, and the foreign
            // side has no filter. Neither allowed index leads with a join field, so INLJ is not
            // possible in either direction.
            // Unlike classic, join optimization lifts the '$natural' hint requirement to always enable
            // collection scans. So, both access paths are collection scans with the hints still applied.
            const settings = this.settings({
                hints: [
                    this.hintsFor(this.base, [{_id: 1}]),
                    this.hintsFor(this.foreign, [{c: 1}]),
                ],
            });

            const explain = this.explain(this.joinPipeline, settings);
            assert(joinOptUsed(explain), "expected join optimization", {explain});
            assert(
                !usedIndexedNestLoopJoinEmbedding(explain),
                "INLJ used although no allowed index satisfies the join predicate",
                {explain},
            );
            assert.eq(indexNamesUsed(explain).size, 0, "expected no indexes to be used", {explain});
            assert(usesCollScan(explain), "expected collection scans as access paths", {explain});
            assertArrayEq({actual: this.results(this.joinPipeline, settings), expected});
        });

        it("rejects forced INLJ when no hinted index can be probed", function () {
            // Neither '_id' (base) nor 'c_1' (foreign) can join 'fk' == 'k', so INLJ is impossible.
            const settings = this.settings({
                hints: [
                    this.hintsFor(this.base, [{_id: 1}]),
                    this.hintsFor(this.foreign, [{c: 1}]),
                ],
                knobs: kForceInlj,
            });

            // TODO SERVER-139678: This error comes from enumeration. Once planning is
            // retried without indexHints, this test should no longer assert a failure.
            assert.commandFailedWithCode(
                this.db.runCommand({
                    aggregate: this.base.getName(),
                    pipeline: this.joinPipeline,
                    cursor: {},
                    querySettings: settings,
                }),
                ErrorCodes.QueryRejectedBySettings,
            );
        });
    });

    describe("interaction with 'notablescan'", function () {
        it("bails out of join optimization when no hinted index can answer a filter", function () {
            // Same settings as the collection scan test above, which gets collection scans because
            // join optimization lifts the restriction that hints without '$natural' impose.
            // 'notablescan' is still honored, so the base side's filter (k < 5) has no access path
            // ('k_1' is excluded by the hints) and join optimization bails out.
            // TODO SERVER-139678: Once retry is implemented, this test should assert that index
            // hints are ignored instead of the fallback to non-join planning.
            const settings = this.settings({
                hints: [
                    this.hintsFor(this.base, [{_id: 1}]),
                    this.hintsFor(this.foreign, [{c: 1}]),
                ],
                knobs: kNoTableScan,
            });

            const explain = this.explain(this.joinPipeline, settings);
            assert(!joinOptUsed(explain), "expected join optimization to bail out", {explain});
        });
    });

    // TODO SERVER-139678: Once retry is implemented, test that a retried plan that ignores query
    // settings can be stored and read from the join plan cache.

    describe("interaction with .hint()", function () {
        it("bails out of join optimization when '.hint()' is set", function () {
            const explain = this.base.explain().aggregate(this.joinPipeline, {hint: {k: 1}});
            assert(!joinOptUsed(explain), "join optimization used despite a .hint()", {explain});
        });
    });
});
