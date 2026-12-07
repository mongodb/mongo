/**
 * Tests that the join plan cache respects the 'disablePlanCache' query setting: a query with the
 * setting neither consults nor populates the join plan cache, while the same shape without the
 * setting does.
 *
 * @tags: [
 *   requires_sbe,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {assertJoinPlanCacheStats, setNonArrayValidator} from "jstests/libs/query/join_utils.js";
import {QuerySettingsUtils} from "jstests/libs/query/query_settings_utils.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

describe("disablePlanCache query setting", function () {
    let rst;
    let db;
    let local;
    let foreign;
    let qsutils;
    let pipeline;

    before(function () {
        rst = new ReplSetTest({
            nodes: 1,
            nodeOptions: {
                setParameter: {
                    internalEnableJoinOptimization: true,
                    internalEnableJoinPlanCache: true,
                    featureFlagPathArrayness: true,
                    featureFlagQueryTypeInference: true,
                },
            },
        });
        rst.startSet();
        rst.initiate();
        db = rst.getPrimary().getDB(jsTestName());

        local = db[jsTestName() + "_local"];
        foreign = db[jsTestName() + "_foreign"];
        assert.commandWorked(
            local.insertMany([
                {a: 1, b: 1},
                {a: 1, b: 2},
                {a: 2, b: 1},
            ]),
        );
        setNonArrayValidator(local, ["a", "b"]);
        assert.commandWorked(
            foreign.insertMany([
                {a: 1, c: "foo"},
                {a: 2, c: "bar"},
            ]),
        );
        setNonArrayValidator(foreign, ["a", "c"]);

        pipeline = [
            {$lookup: {from: foreign.getName(), localField: "a", foreignField: "a", as: "f"}},
            {$unwind: "$f"},
        ];

        qsutils = new QuerySettingsUtils(db, local.getName());
        assert.commandWorked(db.getSiblingDB("admin").runCommand({clearJoinPlanCache: 1}));
    });

    after(function () {
        rst.stopSet();
    });

    it("caches plans for a shape without the setting", function () {
        assertJoinPlanCacheStats({
            db,
            fn: () => {
                assert.neq(local.aggregate(pipeline).toArray().length, 0);
            },
            expectedHits: 0,
            expectedMisses: 1,
        });
        assertJoinPlanCacheStats({
            db,
            fn: () => {
                assert.neq(local.aggregate(pipeline).toArray().length, 0);
            },
            expectedHits: 1,
            expectedMisses: 0,
        });
    });

    it("a shape with the setting neither consults nor populates the join plan cache", function () {
        const representativeQuery = qsutils.makeAggregateQueryInstance({
            aggregate: local.getName(),
            pipeline: pipeline,
        });
        qsutils.withQuerySettings(
            representativeQuery,
            {queryKnobs: {disablePlanCache: true}},
            () => {
                assert.commandWorked(db.getSiblingDB("admin").runCommand({clearJoinPlanCache: 1}));

                assertJoinPlanCacheStats({
                    db,
                    fn: () => {
                        assert.neq(local.aggregate(pipeline).toArray().length, 0);
                    },
                    expectedHits: 0,
                    expectedMisses: 0,
                });

                const stats = db
                    .getSiblingDB("admin")
                    .aggregate([{$joinPlanCacheStats: {}}])
                    .toArray();
                assert.eq(0, stats.length, "expected an empty join plan cache", {stats});

                assertJoinPlanCacheStats({
                    db,
                    fn: () => {
                        assert.neq(local.aggregate(pipeline).toArray().length, 0);
                    },
                    expectedHits: 0,
                    expectedMisses: 0,
                });
            },
        );
    });

    it("per-query settings disable the join plan cache for a single command", function () {
        assertJoinPlanCacheStats({
            db,
            fn: () => {
                assert.neq(
                    local
                        .aggregate(pipeline, {
                            querySettings: {queryKnobs: {disablePlanCache: true}},
                        })
                        .toArray().length,
                    0,
                );
            },
            expectedHits: 0,
            expectedMisses: 0,
        });
    });
});
