/**
 * @tags: [requires_fcv_91, requires_sbe, requires_sharding]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getQueryPlanner} from "jstests/libs/query/analyze_plan.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {fc} from "jstests/third_party/fast_check/fc-3.1.0.js";

const docArb = fc.record({
    shardKey: fc.constantFrom(-1, 1),
    groupKey: fc.integer({min: -2, max: 2}),
    value: fc.integer({min: -20, max: 20}),
});
const workloadArb = fc.record({
    exponent: fc.integer({min: 10, max: 12}),
    extraDocs: fc.array(docArb, {maxLength: 24}),
    streaming: fc.constantFrom([true, true], [true, false], [false, true]),
});

function exactGroups(docs) {
    const groups = new Map();
    for (const {groupKey, value} of docs) {
        const group = groups.get(groupKey) ?? {_id: groupKey, total: 0n, count: 0};
        group.total += BigInt(value);
        group.count++;
        groups.set(groupKey, group);
    }
    return Array.from(groups.values(), (group) => ({...group, total: Number(group.total)}));
}

describe("SBE streaming partial groups", function () {
    let st;
    let coll;

    before(function () {
        st = new ShardingTest({
            config: 1,
            shards: 2,
            rsOptions: {
                nodes: 1,
            },
        });
        coll = st.s.getDB(jsTestName()).coll;
        st.shardColl(coll, {shardKey: 1}, {shardKey: 0});
        assert.commandWorked(coll.createIndex({groupKey: 1}));
    });

    after(function () {
        st?.stop();
    });

    it("merges exact sums and counts from streaming and hash aggregation", function () {
        const shards = [st.shard0, st.shard1];
        const pipeline = [
            {$match: {groupKey: {$gte: -2}}},
            {$group: {_id: "$groupKey", total: {$sum: "$value"}, count: {$count: {}}}},
        ];
        const options = {hint: {groupKey: 1}, allowDiskUse: false};

        fc.assert(
            fc.property(workloadArb, ({exponent, extraDocs, streaming}) => {
                const magnitude = 2 ** exponent;
                const docs = [
                    {shardKey: -1, groupKey: 0, value: magnitude},
                    {shardKey: -1, groupKey: 0, value: 1},
                    {shardKey: 1, groupKey: 0, value: -magnitude},
                    ...extraDocs,
                ];
                assert.commandWorked(coll.deleteMany({}));
                assert.commandWorked(coll.insertMany(docs));
                for (const [i, shard] of shards.entries()) {
                    assert.commandWorked(
                        shard.adminCommand({
                            setParameter: 1,
                            featureFlagSbeStreamingGroup: streaming[i],
                        }),
                    );
                }

                const explain = coll.explain().aggregate(pipeline, options);
                assert(
                    explain.splitPipeline.mergerPart.some((stage) => stage.$group?.$doingMerge),
                    {
                        explain,
                    },
                );
                for (const [i, {shardName}] of shards.entries()) {
                    const {winningPlan} = getQueryPlanner(explain.shards[shardName]);
                    const stage = streaming[i]
                        ? /\bstreaming_group\s*\[/
                        : /\b(?:compact_)?group\s*\[/;
                    assert(
                        stage.test(winningPlan.slotBasedPlan?.stages ?? ""),
                        "unexpected shard plan",
                        {
                            shardName,
                            streaming,
                            winningPlan,
                        },
                    );
                }
                assert.sameMembers(exactGroups(docs), coll.aggregate(pipeline, options).toArray());
            }),
            {numRuns: 100, ...TestData.fastCheckParameters},
        );
    });
});
