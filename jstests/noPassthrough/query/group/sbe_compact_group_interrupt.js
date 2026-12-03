/**
 * @tags: [requires_fcv_91, requires_profiling]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getLatestProfilerEntry} from "jstests/libs/profiler.js";
import {getWinningPlanFromExplain} from "jstests/libs/query/analyze_plan.js";

describe("Interrupt checks during compact SBE accumulator evaluation", function () {
    const arrayLength = 256 * 1024;
    let conn;
    let coll;

    before(function () {
        conn = MongoRunner.runMongod({
            setParameter: {
                featureFlagSbeCompactHashAgg: true,
                featureFlagSbeStreamingGroup: true,
                internalQueryFrameworkControl: "trySbeEngine",
            },
        });
        assert.neq(conn, null, "mongod failed to start");
        coll = conn.getDB(jsTestName()).coll;
        assert.commandWorked(coll.insertOne({k: 1, values: Array(arrayLength).fill(0)}));
        assert.commandWorked(coll.createIndex({k: 1}));
        assert.commandWorked(coll.getDB().setProfilingLevel(2));
    });

    after(function () {
        if (conn) {
            MongoRunner.stopMongod(conn);
        }
    });

    for (const {stageName, prefix, hint} of [
        {stageName: "compact_group", prefix: [], hint: {$natural: 1}},
        {stageName: "streaming_group", prefix: [{$sort: {k: 1}}], hint: {k: 1}},
    ]) {
        it(`${stageName} checks for interrupts during a full $in scan in $push`, function () {
            const pipeline = [
                ...prefix,
                {$group: {_id: "$k", found: {$push: {$in: [1, "$values"]}}}},
            ];
            const options = {allowDiskUse: false, hint};
            const explain = coll.explain().aggregate(pipeline, options);
            const stage = getWinningPlanFromExplain(explain, true)
                ?.stages.split(/^\s*\[\d+\] /m)
                .find((text) => text.startsWith(`${stageName} `));
            assert(
                stage?.includes("_compactPush(") && stage.includes("isMember("),
                "expected $in inside the compact accumulator",
                {explain},
            );

            assert.eq(
                [{_id: 1, found: [false]}],
                coll.aggregate(pipeline, {...options, comment: stageName}).toArray(),
            );
            const {numInterruptChecks} = getLatestProfilerEntry(coll.getDB(), {
                "command.comment": stageName,
            });
            assert.gte(
                numInterruptChecks,
                arrayLength / 2048,
                "expected periodic interrupt checks",
            );
        });
    }
});
