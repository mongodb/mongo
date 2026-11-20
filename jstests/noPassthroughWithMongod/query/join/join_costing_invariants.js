// Test basic join costing invariants that are expected to hold regardless of the
// actual coefficients that are used or any future calibration work.
// @tags: [
//   requires_sbe,
//   requires_fcv_90
// ]

import {after, before, describe, it} from "jstests/libs/mochalite.js";

import {checkJoinOptimizationStatus} from "jstests/libs/query/sbe_util.js";
import {checkPauseAfterPopulate} from "jstests/libs/query_optimization/pause_after_populate.js";
import {enableQueryTypeInference, setNonArrayValidator} from "jstests/libs/query/join_utils.js";

const joinOptimizationStatus = checkJoinOptimizationStatus(typeof db === "undefined" ? null : db);
if (!joinOptimizationStatus) {
    jsTest.log.info("Join costing test is skipped as Join Optimization is not enabled.");
    quit();
}

function populate() {
    const collSize = 10000;
    const str_filler = "a".repeat(1000);

    const documents = [];
    for (let i = 0; i < collSize; i++) {
        documents.push({
            i_idx: i,
            i_noidx: i,
            c_idx: 1,
            d_idx: i % 10,
            str: str_filler,
        });
    }

    db.many_rows.insertMany(documents);
    db.many_rows.createIndex({i_idx: 1});
    db.many_rows.createIndex({c_idx: 1});
    db.many_rows.createIndex({d_idx: 1});
    setNonArrayValidator(db.many_rows, ["a", "i_idx", "i_noidx", "c_idx", "d_idx"]);

    // An empty collection
    db.no_rows.createIndex({i_idx: 1});
    setNonArrayValidator(db.no_rows, ["a", "i_idx"]);

    // Collection with a single row
    db.one_row.insert({i_idx: 1});
    db.one_row.createIndex({i_idx: 1});
    setNonArrayValidator(db.one_row, ["a", "i_idx"]);
}

function getValueByPath(obj, path) {
    /**
     * Given a dotted path provided as string, return the corresponding key in the object.
     */

    const parts = path.split(".");

    let current = obj;
    for (let part of parts) {
        // Check for array index (e.g., keyName[0])
        const match = part.match(/^([^\[]+)(\[(\d+)\])?$/);
        if (!match) return undefined;

        const key = match[1];
        const index = match[3] !== undefined ? parseInt(match[3], 10) : undefined;

        current = current?.[key];
        if (index !== undefined) {
            current = current?.[index];
        }

        if (current === undefined) return undefined;
    }
    return current;
}

function getCost(command, path) {
    /**
     * Extract the costEstimate from a command for the given dotted path.
     */

    command["cursor"] = {};

    const explain = assert.commandWorked(
        db.runCommand({
            explain: command,
            verbosity: "queryPlanner",
        }),
    );

    assert(
        explain.hasOwnProperty("queryPlanner"),
        `Expected explain output to have 'queryPlanner' field: ${JSON.stringify(explain)}`,
    );
    assert(
        explain.queryPlanner.hasOwnProperty("winningPlan"),
        `Expected explain output to have 'winningPlan' field: ${JSON.stringify(explain)}`,
    );
    const winningPlan = explain.queryPlanner.winningPlan;

    print(`Winning plan for command ${JSON.stringify(command)}: ${JSON.stringify(winningPlan)}`);

    return Number(Number(getValueByPath(winningPlan, path + ".costEstimate")).toFixed(3));
}

function assertCostGt(command1, command2, path) {
    assert(path !== undefined);
    const cost1 = getCost(command1, path);
    const cost2 = getCost(command2, path);

    assert.gt(
        cost2,
        cost1,
        `Expected cost at '${path}' of command #2 (${cost2}) to be greater than cost of command #1 (${cost1}).`,
    );
}

function assertCostEq(command1, command2, path) {
    assert(path !== undefined);
    const cost1 = getCost(command1, path);
    const cost2 = getCost(command2, path);

    assert.eq(
        cost1,
        cost2,
        `Expected cost at '${path}' of command #1 (${cost1}) to be equal to cost of command #2 (${cost2}).`,
    );
}

function assertCostsAlmostZero(commands, path, threshold = 0.1) {
    assert(path !== undefined);
    for (const command of commands) {
        const cost = getCost(command, path);
        assert(
            cost < threshold,
            `Expected cost at path '${path}' to be less than ${threshold} (${cost}).`,
        );
    }
}

let restoreQueryTypeInference;
before(() => {
    restoreQueryTypeInference = enableQueryTypeInference(db);
    populate();
    checkPauseAfterPopulate();
});
after(() => {
    if (restoreQueryTypeInference) {
        restoreQueryTypeInference();
    }
});

describe("Costing of individual inputs to a join", () => {
    it("Empty inputs should have near-zero costs", () => {
        assertCostsAlmostZero(
            [
                {
                    aggregate: "no_rows",
                    pipeline: [
                        {
                            "$lookup": {
                                "from": "many_rows",
                                "localField": "a",
                                "foreignField": "a",
                                "as": "a",
                            },
                        },
                        {"$unwind": "$a"},
                    ],
                },
                {
                    aggregate: "many_rows",
                    pipeline: [
                        {
                            "$lookup": {
                                "from": "no_rows",
                                "localField": "a",
                                "foreignField": "a",
                                "as": "a",
                            },
                        },
                        {"$unwind": "$a"},
                    ],
                },
            ],
            "queryPlan.inputStages[0]",
        );
    });

    it("Inputs with no matching rows should have near-zero costs (IXSCAN)", () => {
        // CBR's sampling estimator observes zero matches for 'i_idx: -1' but the sample only
        // covers part of the collection, so CardinalityEstimator::clampZeroEstimates replaces
        // the Sampling-sourced zero with kMinCE (1) to avoid the cost-model degeneracy this
        // ticket fixes. Cost is therefore the fixed FETCH+IXSCAN overhead for one row
        // (~1 unit) rather than collapsing to minCost.
        assertCostsAlmostZero(
            [
                {
                    aggregate: "many_rows",
                    pipeline: [
                        {
                            "$lookup": {
                                "from": "many_rows",
                                "localField": "a",
                                "foreignField": "a",
                                "as": "a",
                            },
                        },
                        {"$unwind": "$a"},
                        {"$match": {i_idx: -1}},
                    ],
                },
                {
                    aggregate: "many_rows",
                    pipeline: [
                        {
                            "$lookup": {
                                "from": "many_rows",
                                "localField": "a",
                                "foreignField": "a",
                                pipeline: [{$match: {i_idx: -1}}],
                                "as": "a",
                            },
                        },
                        {"$unwind": "$a"},
                    ],
                },
            ],
            "queryPlan.inputStages[0]",
            2.0,
        );
    });

    it("Larger base table should have higher cost", () => {
        assertCostGt(
            {
                aggregate: "one_row",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "a",
                            "foreignField": "a",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "a",
                            "foreignField": "a",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            "queryPlan.inputStages[0]",
        );
    });

    it("More matching base-table documents should have higher cost (COLLSCAN).", () => {
        assertCostGt(
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "a",
                            "foreignField": "a",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                    {"$match": {i_noidx: {$gt: 500}}},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "a",
                            "foreignField": "a",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                    {"$match": {i_noidx: {$gt: 250}}},
                ],
            },
            "queryPlan.inputStages[0]",
        );
    });

    it("More matching base-collection documents should have higher cost (IXSCAN + FETCH).", () => {
        assertCostGt(
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "a",
                            "foreignField": "a",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                    {"$match": {i_idx: {$lt: 50}}},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "a",
                            "foreignField": "a",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                    {"$match": {i_idx: {$lt: 250}}},
                ],
            },
            "queryPlan.inputStages[0]",
        );
    });

    it("Larger $lookup collection should have higher cost.", () => {
        assertCostGt(
            {
                aggregate: "one_row",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "one_row",
                            "localField": "a",
                            "foreignField": "a",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            {
                aggregate: "one_row",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "a",
                            "foreignField": "a",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            "queryPlan.inputStages[1]",
        );
    });

    it("COLLSCAN should have a higher cost than a narrow FETCH + IXSCAN.", () => {
        assertCostGt(
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "a",
                            "foreignField": "a",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                    {"$match": {"i_idx": 1}},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "a",
                            "foreignField": "a",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                    {"$match": {"i_noidx": 1}},
                ],
            },
            "queryPlan.inputStages[0]",
        );
    });
});

describe("Costing entire joins", () => {
    it("Joins over an empty collection should have an almost-zero cost.", () => {
        assertCostsAlmostZero(
            [
                {
                    aggregate: "no_rows",
                    pipeline: [
                        {
                            "$lookup": {
                                "from": "many_rows",
                                "localField": "a",
                                "foreignField": "a",
                                "as": "a",
                            },
                        },
                        {"$unwind": "$a"},
                    ],
                },
                {
                    aggregate: "many_rows",
                    pipeline: [
                        {
                            "$lookup": {
                                "from": "no_rows",
                                "localField": "a",
                                "foreignField": "a",
                                "as": "a",
                            },
                        },
                        {"$unwind": "$a"},
                    ],
                },
            ],
            "queryPlan",
        );
    });

    it("Joins with empty input should have an almost-zero cost (IXSCAN).", () => {
        // See "Inputs with no matching rows (IXSCAN)" above: with CardinalityEstimator's
        // zero-estimate clamp, the empty-match IXSCAN is costed as one-row, so the whole
        // NLJ is cost-equivalent to a 1-row x many_rows join (~25) rather than collapsing
        // to minCost.
        assertCostsAlmostZero(
            [
                {
                    aggregate: "many_rows",
                    pipeline: [
                        {
                            "$lookup": {
                                "from": "many_rows",
                                "localField": "a",
                                "foreignField": "a",
                                "as": "a",
                            },
                        },
                        {"$unwind": "$a"},
                        {"$match": {i_idx: -1}},
                    ],
                },
                {
                    aggregate: "many_rows",
                    pipeline: [
                        {
                            "$lookup": {
                                "from": "many_rows",
                                "localField": "a",
                                "foreignField": "a",
                                pipeline: [{$match: {i_idx: -1}}],
                                "as": "a",
                            },
                        },
                        {"$unwind": "$a"},
                    ],
                },
            ],
            "queryPlan",
            30.0,
        );
    });

    it("Join should have higher cost on larger inputs", () => {
        assertCostGt(
            {
                aggregate: "one_row",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "one_row",
                            "localField": "a",
                            "foreignField": "a",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "one_row",
                            "localField": "a",
                            "foreignField": "a",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            "queryPlan",
        );

        assertCostGt(
            {
                aggregate: "one_row",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "one_row",
                            "localField": "a",
                            "foreignField": "a",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            {
                aggregate: "one_row",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "a",
                            "foreignField": "a",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            "queryPlan",
        );
    });

    it("Join with a more selective join condition should have a lower cost", () => {
        assertCostGt(
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "d_idx",
                            "foreignField": "d_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "c_idx",
                            "foreignField": "c_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            "queryPlan",
        );

        assertCostGt(
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "d_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "d_idx",
                            "foreignField": "d_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            "queryPlan",
        );
    });

    it("Symmetrical joins should have identical costs", () => {
        assertCostEq(
            {
                aggregate: "one_row",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "one_row",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            "queryPlan",
        );
    });

    it("N-table join should have a higher cost than a (N-1)-table join", () => {
        assertCostGt(
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            "queryPlan",
        );

        assertCostGt(
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "c",
                        },
                    },
                    {"$unwind": "$c"},
                ],
            },
            "queryPlan",
        );
    });

    it("3-table join with empty table at any position should have a near-zero cost", () => {
        assertCostsAlmostZero(
            [
                {
                    aggregate: "no_rows",
                    pipeline: [
                        {
                            "$lookup": {
                                "from": "many_rows",
                                "localField": "i_idx",
                                "foreignField": "i_idx",
                                "as": "a",
                            },
                        },
                        {"$unwind": "$a"},

                        {
                            "$lookup": {
                                "from": "many_rows",
                                "localField": "i_idx",
                                "foreignField": "i_idx",
                                "as": "b",
                            },
                        },
                        {"$unwind": "$b"},
                    ],
                },
                {
                    aggregate: "many_rows",
                    pipeline: [
                        {
                            "$lookup": {
                                "from": "no_rows",
                                "localField": "i_idx",
                                "foreignField": "i_idx",
                                "as": "a",
                            },
                        },
                        {"$unwind": "$a"},

                        {
                            "$lookup": {
                                "from": "many_rows",
                                "localField": "i_idx",
                                "foreignField": "i_idx",
                                "as": "b",
                            },
                        },
                        {"$unwind": "$b"},
                    ],
                },
                {
                    aggregate: "many_rows",
                    pipeline: [
                        {
                            "$lookup": {
                                "from": "many_rows",
                                "localField": "i_idx",
                                "foreignField": "i_idx",
                                "as": "a",
                            },
                        },
                        {"$unwind": "$a"},

                        {
                            "$lookup": {
                                "from": "no_rows",
                                "localField": "i_idx",
                                "foreignField": "i_idx",
                                "as": "b",
                            },
                        },
                        {"$unwind": "$b"},
                    ],
                },
            ],
            "queryPlan",
        );
    });

    it("3-table joins should have identical costs regardless of syntactic order", () => {
        assertCostEq(
            {
                aggregate: "one_row",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "one_row",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            "queryPlan",
        );

        assertCostEq(
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "one_row",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "one_row",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            "queryPlan",
        );

        assertCostEq(
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                            pipeline: [{$match: {i_idx: {$lt: 50}}}],
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                            pipeline: [{$match: {i_idx: {$lt: 50}}}],
                        },
                    },
                    {"$unwind": "$a"},
                ],
            },
            "queryPlan",
        );
    });

    it("3-table join with higher join predicate cardinality should have a higher cost", () => {
        assertCostGt(
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "d_idx",
                            "foreignField": "d_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            "queryPlan",
        );

        assertCostGt(
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "d_idx",
                            "foreignField": "d_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            "queryPlan",
        );
    });

    it("3-table join with higher table predicate cardinality should have a higher cost", () => {
        assertCostGt(
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                            pipeline: [{$match: {i_idx: {$lt: 50}}}],
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                            pipeline: [{$match: {i_idx: {$lt: 100}}}],
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            "queryPlan",
        );

        assertCostGt(
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                            pipeline: [{$match: {i_idx: {$lt: 900}}}],
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            {
                aggregate: "many_rows",
                pipeline: [
                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "a",
                        },
                    },
                    {"$unwind": "$a"},

                    {
                        "$lookup": {
                            "from": "many_rows",
                            "localField": "i_idx",
                            "foreignField": "i_idx",
                            "as": "b",
                        },
                    },
                    {"$unwind": "$b"},
                ],
            },
            "queryPlan",
        );
    });
});
