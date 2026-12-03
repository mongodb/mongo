/**
 * Tests the array-result set builtins through SBE lowering, including prepared constants.
 * @tags: [
 *   featureFlagSbeArraySetExpressions,
 *   requires_fcv_91,
 *   assumes_unsharded_collection,
 *   do_not_wrap_aggregations_in_facets,
 * ]
 */
import {describe, it} from "jstests/libs/mochalite.js";
import {getWinningPlanFromExplain} from "jstests/libs/query/analyze_plan.js";
import {checkSbeFullyEnabled} from "jstests/libs/query/sbe_util.js";

if (!checkSbeFullyEnabled(db)) {
    jsTest.log.info("Skipping test because full SBE execution is not enabled");
    quit();
}

function check(coll, expression, builtin, rhs, collation, expected) {
    const pipeline = [{$project: {_id: 0, result: {[expression]: ["$lhs", rhs]}}}];
    const explain = coll.explain().aggregate(pipeline, {collation});
    const plan = getWinningPlanFromExplain(explain, true);
    assert(plan, "Expected SBE execution", {explain});
    assert(plan.stages.includes(builtin), "Expected new set builtin", {builtin, plan});
    const actual = coll.aggregate(pipeline, {collation}).toArray()[0].result;
    if (Array.isArray(expected)) {
        assert.sameMembers(actual, expected);
    } else {
        assert.eq(actual, expected);
    }
}

describe("SBE array-result set expressions", function () {
    it("uses the new builtins with binary and case-insensitive comparison", function () {
        const coll = db.set_array_sbe;
        coll.drop();
        assert.commandWorked(coll.insert({_id: 0, lhs: ["A", "b", "A"]}));
        const cases = [
            {
                expression: "$setUnion",
                builtin: "setUnionArray",
                testcases: [
                    {rhs: ["a", "c"], binary: ["A", "b", "a", "c"], collated: ["A", "b", "c"]},
                ],
            },
            {
                expression: "$setIntersection",
                builtin: "setIntersectionArray",
                testcases: [{rhs: ["a", "c"], binary: [], collated: ["A"]}],
            },
            {
                expression: "$setDifference",
                builtin: "setDifferenceArray",
                testcases: [{rhs: ["a", "c"], binary: ["A", "b"], collated: ["b"]}],
            },
            {
                expression: "$setEquals",
                builtin: "setEqualsArray",
                testcases: [
                    {rhs: ["a", "c"], binary: false, collated: false},
                    {rhs: ["a", "B"], binary: false, collated: true},
                ],
            },
            {
                expression: "$setIsSubset",
                builtin: "setIsSubsetArray",
                testcases: [
                    {rhs: ["a", "c"], binary: false, collated: false},
                    {rhs: ["a", "B"], binary: false, collated: true},
                ],
            },
        ];
        for (const {expression, builtin, testcases} of cases) {
            for (const {rhs, binary, collated} of testcases) {
                check(coll, expression, builtin, rhs, {locale: "simple"}, binary);
                check(coll, expression, builtin, rhs, {locale: "en", strength: 2}, collated);
            }
        }
    });
});
