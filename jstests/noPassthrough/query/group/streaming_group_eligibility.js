/**
 * Asserts that for plans whose pushed-down $group could run as a streaming $group, the
 * 'eligibleForStreamingGroup' plan shape counter in query stats is counted correctly, and the
 * resulting plan contains a streaming group stage when the streaming group feature flag is enabled.
 *
 * @tags: [
 *   requires_fcv_91,
 *   requires_sharding,
 * ]
 */
import {getNestedProperties, getQueryPlanners} from "jstests/libs/query/analyze_plan.js";
import {
    getQueryStats,
    getQueryStatsServerParameters,
    resetQueryStatsStore,
} from "jstests/libs/query/query_stats_utils.js";
import {checkSbeStatus, kSbeRestricted} from "jstests/libs/query/sbe_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

const docs = Array.from({length: 20}, (_, i) => ({
    _id: i,
    a: i % 5,
    b: i % 3,
    c: i,
    s: "str" + (i % 4),
    x: {y: i % 2},
}));

function makeHelpers(db, collName, flagConns, streamingEnabled) {
    const conn = db.getMongo();
    const coll = db[collName];
    for (const flagConn of flagConns) {
        assert.commandWorked(
            flagConn.getDB("admin").runCommand({
                setParameter: 1,
                featureFlagSbeStreamingGroup: streamingEnabled,
            }),
        );
    }

    function nodeCounters(pipeline, options = {}, runs = 1) {
        resetQueryStatsStore(conn, "1MB");
        for (let i = 0; i < runs; i++) {
            coll.aggregate(pipeline, options).itcount();
        }
        const stats = getQueryStats(conn, {collName});
        assert.eq(1, stats.length, "expected exactly one query stats entry", {stats});
        const metrics = stats[0].metrics;
        const queryPlanner = metrics.hasOwnProperty("queryPlanner")
            ? metrics.queryPlanner
            : metrics;
        return queryPlanner.planShapeCounters?.nodes ?? {};
    }

    function assertCounts(nodes, {group, eligible}, context) {
        const assertMsg = {context, streamingEnabled, nodes};
        assert.eq(group, Number(nodes.group ?? 0) + Number(nodes.streamingGroup ?? 0), assertMsg);
        assert.eq(eligible, Number(nodes.eligibleForStreamingGroup ?? 0), assertMsg);
        assert.eq(streamingEnabled ? eligible : 0, Number(nodes.streamingGroup ?? 0), assertMsg);
    }

    // Counts the streaming and hash $group stages in the lowered SBE plans of the explain, which
    // are the stages that actually run. The block hash group stage is not counted.
    function groupStageCounts(pipeline, options = {}) {
        const explain = coll.explain().aggregate(pipeline, options);
        const sbeStages = getQueryPlanners(explain)
            .flatMap((queryPlanner) => getNestedProperties(queryPlanner, "slotBasedPlan"))
            .map((plan) => plan.stages)
            .join("\n");
        return {
            streaming: (sbeStages.match(/(?<!\w)streaming_group\s*\[/g) ?? []).length,
            hash: (sbeStages.match(/(?<!\w)(?:compact_)?group\s*\[/g) ?? []).length,
        };
    }

    function assertStreamingStages(pipeline, streamingIfEnabled, context, options = {}) {
        assert.eq(
            streamingEnabled ? streamingIfEnabled : 0,
            groupStageCounts(pipeline, options).streaming,
            {context, streamingEnabled, pipeline},
        );
    }

    function setIndexes(indexes) {
        assert.commandWorked(coll.dropIndexes());
        for (const [keyPattern, options] of indexes) {
            assert.commandWorked(coll.createIndex(keyPattern, options ?? {}));
        }
    }

    function runCases(cases) {
        const mismatches = [];
        for (const {
            name,
            indexes,
            pipeline,
            options,
            group,
            eligible,
            loweredStreaming = eligible,
        } of cases) {
            setIndexes(indexes);
            const expectedStreaming = streamingEnabled ? eligible : 0;
            const nodes = nodeCounters(pipeline, options);
            const actual = {
                group: Number(nodes.group ?? 0) + Number(nodes.streamingGroup ?? 0),
                eligible: Number(nodes.eligibleForStreamingGroup ?? 0),
                streaming: Number(nodes.streamingGroup ?? 0),
            };
            if (
                actual.group !== group ||
                actual.eligible !== eligible ||
                actual.streaming !== expectedStreaming
            ) {
                mismatches.push({
                    name,
                    streamingEnabled,
                    expected: {group, eligible, streaming: expectedStreaming},
                    actual,
                    nodes,
                });
            }

            const stages = groupStageCounts(pipeline, options);
            // Logical eligibility describes the input ordering. Unsupported compact accumulators
            // can still cause the stage builder to lower an eligible group to hash aggregation.
            const expectedLoweredStreaming = streamingEnabled ? loweredStreaming : 0;
            if (
                stages.streaming !== expectedLoweredStreaming ||
                stages.hash !== group - expectedLoweredStreaming
            ) {
                mismatches.push({
                    name,
                    streamingEnabled,
                    expectedStages: {
                        streaming: expectedLoweredStreaming,
                        hash: group - expectedLoweredStreaming,
                    },
                    actualStages: stages,
                });
            }
        }
        assert.eq([], mismatches);
    }

    return {
        coll,
        nodeCounters,
        assertCounts,
        assertStreamingStages,
        setIndexes,
        runCases,
    };
}

function eligibleCase(name, indexes, pipeline, options) {
    return {name, indexes, pipeline, options, group: 1, eligible: 1};
}

function ineligibleCase(name, indexes, pipeline, options) {
    return {name, indexes, pipeline, options, group: 1, eligible: 0};
}

const kSum = {total: {$sum: "$c"}};

const standaloneCases = [
    eligibleCase(
        "covered index sort",
        [[{a: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: "$a", ...kSum}}],
    ),
    eligibleCase(
        "index without a predicate",
        [[{a: 1}]],
        [{$sort: {a: 1}}, {$group: {_id: "$a", ...kSum}}],
    ),
    eligibleCase(
        "descending index",
        [[{a: -1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: "$a", ...kSum}}],
    ),
    eligibleCase(
        "leading sort in the opposite direction",
        [[{a: 1}]],
        [{$sort: {a: -1}}, {$group: {_id: "$a", ...kSum}}],
    ),
    eligibleCase(
        "key after an equality prefix",
        [[{a: 1, b: 1}]],
        [{$match: {a: 2}}, {$group: {_id: "$b", ...kSum}}],
    ),
    eligibleCase(
        "key is the leading field of a compound index",
        [[{a: 1, b: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: "$a", ...kSum}}],
    ),
    eligibleCase(
        "inclusion projection before the group",
        [[{a: 1}]],
        [
            {$match: {a: {$gte: 0}}},
            {$project: {_id: 0, a: 1, c: 1}},
            {$group: {_id: "$a", ...kSum}},
        ],
    ),
    eligibleCase(
        "dotted key",
        [[{"x.y": 1}]],
        [{$match: {"x.y": {$gte: 0}}}, {$group: {_id: "$x.y", ...kSum}}],
    ),
    eligibleCase(
        "compact $push and $count accumulators",
        [[{a: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: "$a", all: {$push: "$c"}, n: {$count: {}}}}],
    ),
    {
        ...eligibleCase(
            "unsupported compact accumulators fall back to hash aggregation",
            [[{a: 1}]],
            [
                {$match: {a: {$gte: 0}}},
                {
                    $group: {
                        _id: "$a",
                        all: {$push: "$c"},
                        distinct: {$addToSet: "$b"},
                        mean: {$avg: "$c"},
                        low: {$min: "$c"},
                        high: {$max: "$c"},
                        head: {$first: "$c"},
                        tail: {$last: "$c"},
                        n: {$count: {}},
                    },
                },
            ],
        ),
        loweredStreaming: 0,
    },
    eligibleCase(
        "group followed by other stages",
        [[{a: 1}]],
        [
            {$match: {a: {$gte: 0}}},
            {$group: {_id: "$a", ...kSum}},
            {$sort: {total: 1}},
            {$limit: 2},
        ],
    ),

    {
        name: "no accumulators, planned as a DISTINCT_SCAN",
        indexes: [[{a: 1}]],
        pipeline: [{$match: {a: {$gte: 0}}}, {$group: {_id: "$a"}}],
        group: 0,
        eligible: 0,
    },

    eligibleCase(
        "single-member object key",
        [[{a: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: {k: "$a"}, ...kSum}}],
    ),
    eligibleCase(
        "compound key",
        [[{a: 1, b: 1, c: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: {x: "$a", y: "$b"}, ...kSum}}],
    ),
    eligibleCase(
        "compound key over the whole sort",
        [[{a: 1, b: 1, c: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: {x: "$a", y: "$b", z: "$c"}, n: {$sum: 1}}}],
    ),
    eligibleCase(
        "compound key in a different order from the sort",
        [[{a: 1, b: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: {y: "$b", x: "$a"}, ...kSum}}],
    ),
    eligibleCase(
        "compound key with mixed directions",
        [[{a: 1, b: -1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: {x: "$a", y: "$b"}, ...kSum}}],
    ),
    eligibleCase(
        "compound key with a dotted path",
        [[{"x.y": 1, a: 1}]],
        [{$match: {"x.y": {$gte: 0}}}, {$group: {_id: {p: "$x.y", q: "$a"}, ...kSum}}],
    ),
    eligibleCase(
        "compound key with a repeated path",
        [[{a: 1, b: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: {x: "$a", y: "$a"}, ...kSum}}],
    ),
    eligibleCase(
        "compound key after an equality prefix",
        [[{a: 1, b: 1, c: 1}]],
        [{$match: {a: 2}}, {$group: {_id: {x: "$b", y: "$c"}, n: {$sum: 1}}}],
    ),

    ineligibleCase(
        "partial index, which gives no arrayness",
        [[{a: 1}, {partialFilterExpression: {a: {$gte: 0}}}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: "$a", ...kSum}}],
    ),
    ineligibleCase(
        "sparse index, which gives no arrayness",
        [[{a: 1}, {sparse: true}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: "$a", ...kSum}}],
    ),
    ineligibleCase(
        "wildcard index, which gives no arrayness",
        [[{"$**": 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: "$a", ...kSum}}],
    ),
    ineligibleCase(
        "collection scan",
        [],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: "$a", ...kSum}}],
    ),
    ineligibleCase(
        "index on a different field",
        [[{b: 1}]],
        [{$match: {b: {$gte: 0}}}, {$group: {_id: "$a", ...kSum}}],
    ),
    ineligibleCase(
        "key is not the leading sort field",
        [[{a: 1, b: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: "$b", ...kSum}}],
    ),
    ineligibleCase(
        "equality on the key",
        [[{a: 1}]],
        [{$match: {a: 2}}, {$group: {_id: "$a", ...kSum}}],
    ),
    ineligibleCase(
        "projection overwrites the key",
        [[{a: 1}]],
        [{$match: {a: 2}}, {$project: {_id: 0, a: "$c"}}, {$group: {_id: "$a"}}],
    ),
    ineligibleCase(
        "projection renames a constant into the key",
        [[{a: 1, b: 1}]],
        [{$match: {a: 2}}, {$project: {_id: 0, b: "$a"}}, {$group: {_id: "$b"}}],
    ),
    ineligibleCase(
        "compound key that skips a sort field",
        [[{a: 1, b: 1, c: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: {x: "$a", y: "$c"}}}],
    ),
    ineligibleCase(
        "compound key longer than the sort",
        [[{a: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: {x: "$a", y: "$b"}, ...kSum}}],
    ),
    ineligibleCase(
        "compound key with an equality-bound member",
        [[{a: 1, b: 1}]],
        [{$match: {a: 2}}, {$group: {_id: {x: "$a", y: "$b"}, ...kSum}}],
    ),
    ineligibleCase(
        "compound key with a member that may be an array",
        [[{a: 1, b: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: {x: "$a", y: "$c"}, ...kSum}}],
    ),
    ineligibleCase(
        "compound key with a computed member",
        [[{a: 1, b: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: {x: "$a", y: {$add: ["$b", 1]}}, ...kSum}}],
    ),
    ineligibleCase(
        "compound key with a nested member",
        [[{a: 1, b: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: {x: "$a", y: {z: "$b"}}, ...kSum}}],
    ),
    ineligibleCase(
        "compound key with a whole document member",
        [[{a: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: {x: "$a", y: "$$ROOT"}}}],
    ),
    ineligibleCase(
        "projection renames a constant into a compound key",
        [[{a: 1, b: 1, c: 1}]],
        [
            {$match: {a: 2}},
            {$project: {_id: 0, b: "$a", c: 1}},
            {$group: {_id: {x: "$b", y: "$c"}}},
        ],
    ),
    ineligibleCase(
        "array key",
        [[{a: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: ["$a"], ...kSum}}],
    ),
    ineligibleCase(
        "computed key",
        [[{a: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: {$add: ["$a", 1]}, ...kSum}}],
    ),
    ineligibleCase(
        "constant key",
        [[{a: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: null, ...kSum}}],
    ),
    ineligibleCase(
        "whole document key",
        [[{a: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: "$$ROOT"}}],
    ),
    ineligibleCase(
        "variable key",
        [[{a: 1}]],
        [{$match: {a: {$gte: 0}}}, {$group: {_id: "$$v", ...kSum}}],
        {let: {v: 1}},
    ),
    ineligibleCase(
        "non-simple collation",
        [[{s: 1}, {collation: {locale: "fr"}}]],
        [{$match: {s: {$gte: ""}}}, {$group: {_id: "$s", ...kSum}}],
        {collation: {locale: "fr"}},
    ),
    ineligibleCase(
        "hashed index",
        [[{a: "hashed"}]],
        [{$match: {a: 2}}, {$group: {_id: "$a", ...kSum}}],
    ),
    ineligibleCase(
        "group is not the first pushed-down stage",
        [[{a: 1}]],
        [
            {$match: {a: {$gte: 0}}},
            {$lookup: {from: "foreign", localField: "a", foreignField: "a", as: "f"}},
            {$group: {_id: "$a", ...kSum}},
        ],
    ),
];

function runStandaloneCases(db, streamingEnabled) {
    const collName = jsTestName();
    const {coll, nodeCounters, assertCounts, assertStreamingStages, setIndexes, runCases} =
        makeHelpers(db, collName, [db.getMongo()], streamingEnabled);
    coll.drop();
    assert.commandWorked(coll.insert(docs));
    assert.commandWorked(db.foreign.insert([{a: 1}, {a: 2}]));

    runCases(standaloneCases);

    const eligiblePipeline = [{$match: {a: {$gte: 0}}}, {$group: {_id: "$a", ...kSum}}];

    // Repeated runs count once each, including runs whose plan comes from the plan cache. Two
    // indexes on 'a' make the planner multiplan and cache the winner.
    {
        setIndexes([[{a: 1}], [{a: 1, c: 1}]]);
        assertCounts(
            nodeCounters(eligiblePipeline, {}, 4),
            {group: 4, eligible: 4},
            "repeated runs",
        );
        const cacheEntries = coll.aggregate([{$planCacheStats: {}}]).toArray();
        assert(
            cacheEntries.some((entry) => entry.isActive),
            "expected an active plan cache entry",
            {cacheEntries},
        );
        assertCounts(
            nodeCounters(eligiblePipeline),
            {group: 1, eligible: 1},
            "run from the plan cache",
        );
    }

    // Once the key's index becomes multikey, the plan cache is cleared and the next run is
    // planned with the new arrayness, so it is not counted as eligible.
    {
        setIndexes([[{a: 1}], [{a: 1, c: 1}]]);
        assertCounts(
            nodeCounters(eligiblePipeline, {}, 3),
            {group: 3, eligible: 3},
            "before multikey",
        );
        assertStreamingStages(eligiblePipeline, 1, "before multikey");
        assert.commandWorked(
            coll.insert({_id: "multikey", a: [1, 2], b: 0, c: 0, s: "", x: {y: 0}}),
        );
        assertCounts(nodeCounters(eligiblePipeline), {group: 1, eligible: 0}, "after multikey");
        assertStreamingStages(eligiblePipeline, 0, "after multikey");
        assert.commandWorked(coll.deleteOne({_id: "multikey"}));
    }

    // A multikey index on a different field leaves the key eligible.
    {
        setIndexes([[{a: 1, b: 1}]]);
        assert.commandWorked(
            coll.insert({_id: "multikeyB", a: 1, b: [1, 2], c: 0, s: "", x: {y: 0}}),
        );
        assertCounts(
            nodeCounters(eligiblePipeline),
            {group: 1, eligible: 1},
            "other field multikey",
        );
        assertStreamingStages(eligiblePipeline, 1, "other field multikey");
        assertCounts(
            nodeCounters([{$match: {a: 1}}, {$group: {_id: "$b"}}]),
            {group: 1, eligible: 0},
            "key is multikey",
        );
        assertStreamingStages([{$match: {a: 1}}, {$group: {_id: "$b"}}], 0, "key is multikey");
        assert.commandWorked(coll.deleteOne({_id: "multikeyB"}));
    }

    // A $group that runs in the classic engine has no GROUP node, so neither counter is set.
    {
        setIndexes([[{a: 1}]]);
        assert.commandWorked(
            db.adminCommand({setParameter: 1, internalQueryFrameworkControl: "forceClassicEngine"}),
        );
        assertCounts(nodeCounters(eligiblePipeline), {group: 0, eligible: 0}, "classic engine");
        assert.commandWorked(
            db.adminCommand({setParameter: 1, internalQueryFrameworkControl: "trySbeRestricted"}),
        );
    }
}

function runShardedCases(st, streamingEnabled) {
    const db = st.s.getDB("test");
    // The shards plan the $group, so they are the ones that need the streaming group flag.
    const flagConns = [st.rs0.getPrimary(), st.rs1.getPrimary()];
    assert.commandWorked(db.foreign.insert([{a: 1}, {a: 2}]));

    // An unsharded collection runs the whole pipeline on its primary shard.
    {
        const {coll, nodeCounters, assertCounts, assertStreamingStages, setIndexes} = makeHelpers(
            db,
            "unsharded",
            flagConns,
            streamingEnabled,
        );
        assert.commandWorked(coll.insert(docs));
        setIndexes([[{a: 1}]]);
        const pipeline = [{$match: {a: {$gte: 0}}}, {$group: {_id: "$a", ...kSum}}];
        {
            assertCounts(nodeCounters(pipeline), {group: 1, eligible: 1}, "unsharded collection");
            assertStreamingStages(pipeline, 1, "unsharded collection");
        }
    }

    // On a sharded collection, a $group that is split between the shards and the router is
    // marked willBeMerged on the shards, so it is not eligible.
    const {coll, nodeCounters, assertCounts, assertStreamingStages, setIndexes} = makeHelpers(
        db,
        "sharded",
        flagConns,
        streamingEnabled,
    );
    st.shardColl(coll, {c: 1}, {c: 10});
    assert.commandWorked(coll.insert(docs));
    setIndexes([[{a: 1}]]);
    {
        const pipeline = [{$match: {a: {$gte: 0}}}, {$group: {_id: "$a", ...kSum}}];
        {
            assertCounts(nodeCounters(pipeline), {group: 2, eligible: 0}, "split group");
            assertStreamingStages(pipeline, 0, "split group");
        }
    }

    // A $group on the shard key runs entirely on the shards, with no merge on the router.
    {
        const pipeline = [{$match: {c: {$gte: 0}}}, {$group: {_id: "$c", ...kSum}}];
        {
            assertCounts(nodeCounters(pipeline), {group: 2, eligible: 2}, "group on the shard key");
            assertStreamingStages(pipeline, 2, "group on the shard key");
        }
    }
}

{
    const conn = MongoRunner.runMongod(getQueryStatsServerParameters());
    const db = conn.getDB("test");
    if (checkSbeStatus(db) === kSbeRestricted) {
        runStandaloneCases(db, /*streamingEnabled=*/ false);
        runStandaloneCases(db, /*streamingEnabled=*/ true);
    } else {
        jsTest.log.info("Skipping the standalone cases: they need $group pushed down to SBE");
    }
    MongoRunner.stopMongod(conn);
}

for (const streamingEnabled of [false, true]) {
    const st = new ShardingTest({
        shards: 2,
        mongosOptions: getQueryStatsServerParameters(),
        rsOptions: getQueryStatsServerParameters(),
    });
    if (checkSbeStatus(st.s.getDB("test")) === kSbeRestricted) {
        runShardedCases(st, streamingEnabled);
    } else {
        jsTest.log.info("Skipping the sharded cases: they need $group pushed down to SBE");
    }
    st.stop();
}
