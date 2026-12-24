/**
 * End-to-end coverage for internalQueryCBRCEMode "mcvNdvCE": a query whose filter is a conjunction
 * of equalities on fields with persisted field statistics is estimated from the MCV and NDV
 * statistics, and every other query falls back to samplingCE.
 *
 * The collection does not change after analyze, so the collection size at estimation time equals
 * the persisted 'totalDocs', and an MCV estimate equals the value's MCV count.
 *
 * @tags: [
 *   featureFlagPersistentStats,
 *   requires_fcv_91,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getQueryPlanner, getWinningPlanFromExplain} from "jstests/libs/query/analyze_plan.js";
import {ceEqual, setPlanRankerConfig} from "jstests/libs/query/cbr_utils.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

const kNumDocs = 10000;
const kFrequentCount = 6000;

describe("mcvNdvCE", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({
            setParameter: {
                featureFlagPersistentStats: true,
                internalQueryEnablePersistentNDVStats: true,
            },
        });
        this.db = this.conn.getDB("test");
        this.coll = this.db[jsTestName()];

        // 'a' is 0 in 6000 documents and spread over 1..40 in the others; 'b' cycles over 0..9. The
        // value 0 of 'a' is interleaved with the others, so that every contiguous chunk of the
        // collection holds some of it: samplingCE samples chunks, and a sample without a match of
        // 'a: 0' makes CBR hand the plans to the multi-planner, which records no CBR estimates.
        const docs = Array.from({length: kNumDocs}, (_, i) => ({
            a: i % 10 < 6 ? 0 : 1 + (Math.floor(i / 10) % 40),
            b: Math.floor(i / 10) % 10,
        }));
        assert.commandWorked(this.coll.insert(docs));
        // Two indexes give every query on 'a' more than one candidate plan, so CBR ranks them.
        assert.commandWorked(this.coll.createIndexes([{a: 1}, {a: 1, b: 1}]));
        for (const key of ["a", "b"]) {
            assert.commandWorked(
                this.db.runCommand({analyze: this.coll.getName(), statType: "fieldStats", key}),
            );
        }

        setPlanRankerConfig(this.db, {
            internalQueryPlanRanker: "costBased",
            internalQueryCBRCEMode: "mcvNdvCE",
        });

        this.winningPlan = (filter) => getWinningPlanFromExplain(this.coll.find(filter).explain());
    });

    after(function () {
        MongoRunner.stopMongod(this.conn);
    });

    it("estimates an equality on a frequent value from the MCV list", function () {
        const plan = this.winningPlan({a: 0});
        assert.eq(plan.estimatesMetadata.ceSource, "McvNdv", "expected an MCV estimate", {plan});
        assert(ceEqual(plan.cardinalityEstimate, kFrequentCount), "expected the MCV count", {plan});
    });

    it("bypasses and restores persisted MCV estimates when the knob is toggled", function () {
        const filter = {a: 0};
        runWithParamsAllNonConfigNodes(this.db, {internalQueryDisablePersistentStats: true}, () => {
            const explain = this.coll.find(filter).explain();
            const plan = getWinningPlanFromExplain(explain);
            assert.eq(
                plan.estimatesMetadata.ceSource,
                "Sampling",
                "expected sampling when internalQueryDisablePersistentStats is true",
                {plan},
            );
            const sampleMeta =
                getQueryPlanner(explain).ceSamplingMetadata?.[this.coll.getFullName()];
            assert.eq(
                sampleMeta?.sampleSource,
                "onTheFly",
                "expected on-the-fly sampling when internalQueryDisablePersistentStats is true",
                {sampleMeta},
            );
        });
        // Fresh planning can use the original stats without another analyze or any data changes.
        const plan = this.winningPlan(filter);
        assert.eq(plan.estimatesMetadata.ceSource, "McvNdv", "expected an MCV estimate", {plan});
        assert(ceEqual(plan.cardinalityEstimate, kFrequentCount), "expected the MCV count", {plan});
    });

    it("estimates a rare value as non-zero", function () {
        const plan = this.winningPlan({a: 17});
        assert.eq(plan.estimatesMetadata.ceSource, "McvNdv", "expected an MCV estimate", {plan});
        assert.gt(plan.cardinalityEstimate, 0, "expected a non-zero estimate", {plan});
    });

    it("estimates a collection scan filter", function () {
        // 'b' has statistics but no index, so the filter is estimated as a match expression rather
        // than as index bounds. 'b' has 10 values with 1000 documents each, all in the MCV list.
        const plan = this.winningPlan({b: 3});
        assert.eq(plan.stage, "COLLSCAN", "expected a collection scan", {plan});
        assert.eq(plan.estimatesMetadata.ceSource, "McvNdv", "expected an MCV estimate", {plan});
        assert(ceEqual(plan.cardinalityEstimate, kNumDocs / 10), "expected the MCV count", {plan});
    });

    it("estimates $in and conjunctions of equalities", function () {
        for (const filter of [{a: {$in: [0, 17]}}, {a: 0, b: 3}]) {
            const plan = this.winningPlan(filter);
            assert.eq(plan.estimatesMetadata.ceSource, "McvNdv", "expected an MCV estimate", {
                filter,
                plan,
            });
        }
    });

    it("uses the persisted count for a case-insensitive equality", function () {
        const coll = this.db[jsTestName() + "_collated"];
        const caseInsensitiveCollation = {locale: "en", strength: 2};
        assert.commandWorked(
            this.db.createCollection(coll.getName(), {collation: caseInsensitiveCollation}),
        );
        try {
            assert.commandWorked(coll.insertMany([{a: "alpha"}, {a: "ALPHA"}, {a: "beta"}]));
            assert.commandWorked(
                this.db.runCommand({analyze: coll.getName(), statType: "fieldStats", key: "a"}),
            );
            const plan = getWinningPlanFromExplain(coll.find({a: "AlPhA"}).explain());
            assert.eq(plan.estimatesMetadata.ceSource, "McvNdv", "expected an MCV estimate", {
                plan,
            });
            assert(
                ceEqual(plan.cardinalityEstimate, 2),
                "expected the count for both case variants",
                {
                    plan,
                },
            );
        } finally {
            coll.drop();
        }
    });

    it("falls back to sampling when no stats match an explicit collation", function () {
        // A numeric predicate keeps both indexes eligible under the override.
        const plan = getWinningPlanFromExplain(
            this.coll.find({a: 0}).collation({locale: "en"}).explain(),
        );
        assert.eq(plan.estimatesMetadata?.ceSource, "Sampling", "expected a sampling estimate", {
            plan,
        });
    });

    it("falls back to sampling for a range predicate", function () {
        const plan = this.winningPlan({a: 0, b: {$gt: 3}});
        assert.eq(plan.estimatesMetadata?.ceSource, "Sampling", "expected a sampling estimate", {
            plan,
        });
    });

    it("does not use MCV/NDV estimates for a rooted $or", function () {
        // A rooted $or goes through the subplanner, which never uses mcvNdvCE. Its branches use
        // different fields, so the $or is not rewritten to an $in.
        const explain = this.coll.find({$or: [{a: 0}, {b: 3}]}).explain();
        assert(!tojson(explain).includes('"McvNdv"'), "expected no MCV estimate", {explain});
    });

    it("falls back to sampling when persisted field statistics are disabled", function () {
        assert.commandWorked(
            this.db.adminCommand({setParameter: 1, internalQueryEnablePersistentNDVStats: false}),
        );
        try {
            const plan = this.winningPlan({a: 0});
            assert.eq(plan.estimatesMetadata.ceSource, "Sampling", "expected a sampling estimate", {
                plan,
            });
        } finally {
            assert.commandWorked(
                this.db.adminCommand({
                    setParameter: 1,
                    internalQueryEnablePersistentNDVStats: true,
                }),
            );
        }
    });
});
