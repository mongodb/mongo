/**
 * Tests that SBE batches index scans and fetches below blocking sorts and hash groups, and that
 * streaming group takes precedence over batching.
 *
 * @tags: [featureFlagBatchedIndexScanFetch]
 */
import {getPlanStage, getWinningPlanFromExplain} from "jstests/libs/query/analyze_plan.js";

// TODO SERVER-136310: Test forceClassicEngine as well.
const conn = MongoRunner.runMongod({
    setParameter: {
        featureFlagBatchedIndexScanFetch: true,
        featureFlagSbeStreamingGroup: false,
        internalQueryFrameworkControl: "trySbeEngine",
    },
});
assert.neq(null, conn, "mongod failed to start");

try {
    const coll = conn.getDB(jsTestName()).coll;
    // A point bound on 'a' leaves the index ordered by 'k' for streaming grouping. The
    // index cannot provide a sort on 'v' or evaluate the residual predicate on 'b'.
    const hint = {a: 1, k: 1};
    assert.commandWorked(coll.createIndex(hint));
    assert.commandWorked(
        coll.insertMany([
            {_id: 0, a: 1, k: "x", b: 2, v: 30},
            {_id: 1, a: 1, k: "x", b: 2, v: 10},
            {_id: 2, a: 1, k: "y", b: 2, v: 20},
            {_id: 3, a: 2, k: "x", b: 2, v: 5},
            {_id: 4, a: 1, k: "y", b: 3, v: 1},
        ]),
    );

    function assertPlan(pipeline, {stage, batches}) {
        const explain = coll.explain().aggregate(pipeline, {hint});
        const queryPlan = getWinningPlanFromExplain(explain);
        const slotBasedPlan = getWinningPlanFromExplain(explain, true);
        assert(slotBasedPlan, explain);
        assert.eq(batches, /\bbatched_ix(?:seek|scan)\b/.test(slotBasedPlan.stages), explain);
        assert.eq(batches, /\bunordered_fetch\b/.test(slotBasedPlan.stages), explain);
        if (stage) {
            assert(getPlanStage(queryPlan, stage), explain);
        }

        const fetch = getPlanStage(queryPlan, "FETCH");
        assert(fetch, explain);
        assert.docEq({b: {$eq: 2}}, fetch.filter, explain);
        if (batches) {
            assert.docEq({$and: [{a: {$eq: 1}}, {b: {$eq: 2}}]}, fetch.staleKeyFilter, explain);
        } else {
            assert(!fetch.hasOwnProperty("staleKeyFilter"), explain);
        }
        return slotBasedPlan.stages;
    }

    const match = {$match: {a: 1, b: 2}};
    const blockingSort = [match, {$sort: {v: 1}}];
    assertPlan(blockingSort, {stage: "SORT", batches: true});
    const sortedIds = coll
        .aggregate(blockingSort, {hint})
        .toArray()
        .map((doc) => doc._id);
    assert.eq([1, 2, 0], sortedIds);

    // An index-provided sort must preserve the order of the index scan.
    assertPlan([match, {$sort: {k: 1}}], {batches: false});

    const group = [match, {$group: {_id: "$k", total: {$sum: "$v"}}}];
    const expectedGroups = [
        {_id: "x", total: 40},
        {_id: "y", total: 20},
    ];
    assertPlan(group, {stage: "GROUP", batches: true});
    assert.sameMembers(expectedGroups, coll.aggregate(group, {hint}).toArray());

    // With both flags enabled, the same pipeline must keep index order for streaming grouping.
    assert.commandWorked(conn.adminCommand({setParameter: 1, featureFlagSbeStreamingGroup: true}));
    coll.getPlanCache().clear();
    const streamingStages = assertPlan(group, {stage: "STREAMING_GROUP", batches: false});
    assert(/\bstreaming_group\b/.test(streamingStages), streamingStages);
    assert.sameMembers(expectedGroups, coll.aggregate(group, {hint}).toArray());
} finally {
    MongoRunner.stopMongod(conn);
}
