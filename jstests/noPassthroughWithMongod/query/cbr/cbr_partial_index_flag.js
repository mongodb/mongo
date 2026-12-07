/**
 * Partial index scans are costed by sampling CE only when their feature flag is enabled.
 */
import {
    assertChosenRanker,
    ChosenRanker,
    PlanRankerReason,
} from "jstests/libs/query/analyze_plan.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {runWithKnobs} from "jstests/libs/query/knob_utils.js";

const coll = db[jsTestName()];

describe("featureFlagSamplingCEPartialIndexes", function () {
    const query = {a: "value", b: {$gte: 0}};

    before(function () {
        assert.commandWorked(coll.insertOne({a: "value", b: 0}));
        assert.commandWorked(coll.createIndex({a: 1}, {name: "normal"}));
        assert.commandWorked(coll.createIndex({b: 1}, {name: "normal_b"}));
        assert.commandWorked(
            coll.createIndex({a: 1}, {name: "partial", partialFilterExpression: query}),
        );
    });

    after(function () {
        assert(coll.drop());
    });

    it("falls back to multi-planner ranking when partial scans are disabled", function () {
        const flagBefore = assert.commandWorked(
            db.adminCommand({getParameter: 1, featureFlagSamplingCEPartialIndexes: 1}),
        ).featureFlagSamplingCEPartialIndexes.value;
        runWithKnobs(
            db,
            () => {
                for (const enabled of [false, true]) {
                    assert.commandWorked(
                        db.adminCommand({
                            setParameter: 1,
                            featureFlagSamplingCEPartialIndexes: enabled,
                        }),
                    );
                    const explain = assert.commandWorked(
                        db.runCommand({
                            explain: {find: coll.getName(), filter: query},
                            verbosity: "plannerStats",
                        }),
                    );
                    assertChosenRanker(
                        explain,
                        enabled ? ChosenRanker.kCostBased : ChosenRanker.kMultiPlanning,
                        enabled ? undefined : PlanRankerReason.kCBRInestimableNode,
                    );
                }
            },
            {
                internalQueryPlanRanker: "costBased",
                internalQueryCBRCEMode: "samplingCE",
                // This restores the flag afterwards.
                featureFlagSamplingCEPartialIndexes: flagBefore,
            },
        );
    });
});
