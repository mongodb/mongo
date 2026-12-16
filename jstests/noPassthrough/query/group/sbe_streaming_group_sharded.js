/**
 * @tags: [requires_fcv_91, requires_sharding]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getQueryPlanners} from "jstests/libs/query/analyze_plan.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

describe("SBE streaming group on a sharded collection", function () {
    let st;
    let coll;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            rsOptions: {
                setParameter: {
                    featureFlagSbeStreamingGroup: true,
                    featureFlagSbeCompactHashAgg: false,
                    internalQueryFrameworkControl: "trySbeEngine",
                },
            },
        });
        coll = st.s.getDB(jsTestName()).coll;
        st.shardColl(coll, {shardKey: 1}, {shardKey: 0});
        assert.commandWorked(coll.createIndex({groupKey: 1}));
        assert.commandWorked(
            coll.insertMany([
                {shardKey: -2, groupKey: 0, value: 1e16},
                {shardKey: -2, groupKey: 0, value: 1},
                {shardKey: -1, groupKey: 1, value: 2},
                {shardKey: 1, groupKey: 0, value: -1e16},
                {shardKey: 2, groupKey: 1, value: 4},
                {shardKey: 2, groupKey: 1, value: 8},
            ]),
        );
    });

    after(function () {
        st?.stop();
    });

    function checkGroup(key, expected) {
        const pipeline = [
            {$match: {[key]: {$gte: -2}}},
            {$group: {_id: `$${key}`, total: {$sum: "$value"}, count: {$count: {}}}},
        ];
        const options = {hint: {[key]: 1}, allowDiskUse: false};
        const explain = coll.explain().aggregate(pipeline, options);
        const planners = getQueryPlanners(explain);
        assert.eq(2, planners.length, "expected plans from both shards", {explain});
        for (const {winningPlan} of planners) {
            assert(
                /\bstreaming_group\s*\[/.test(winningPlan.slotBasedPlan?.stages ?? ""),
                "expected a streaming group on each shard",
                {winningPlan},
            );
        }
        assert.sameMembers(expected, coll.aggregate(pipeline, options).toArray());
        return explain;
    }

    it("streams complete groups on the shard key", function () {
        const explain = checkGroup("shardKey", [
            {_id: -2, total: 1e16, count: 2},
            {_id: -1, total: 2, count: 1},
            {_id: 1, total: -1e16, count: 1},
            {_id: 2, total: 12, count: 2},
        ]);
        assert(!explain.splitPipeline.mergerPart.some((stage) => "$group" in stage), {explain});
    });

    it("streams partial groups on a non-shard key without rounding partial sums", function () {
        const explain = checkGroup("groupKey", [
            {_id: 0, total: 1, count: 3},
            {_id: 1, total: 14, count: 3},
        ]);
        assert(
            explain.splitPipeline.mergerPart.some((stage) => stage.$group?.$doingMerge),
            {
                explain,
            },
        );
    });
});
