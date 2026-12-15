/**
 * Tests that the join plans remain stable across releases by comparing the actual plans
 * against the expected ones. See README.plan_stability.join_opt.md for more information.
 *
 * This particular set of queries includes projections and additional $match stages both in the
 * main pipeline and in the join sub-pipelines.
 *
 * @tags: [
 * incompatible_aubsan,
 * tsan_incompatible,
 * ]
 *
 */
import {checkSbeRestrictedOrFullyEnabled} from "jstests/libs/query/sbe_util.js";
import {commands} from "jstests/query_golden/test_inputs/plan_stability_pipelines_tpch_fuzzed_match_project_unset.js";
import {isSlowBuild} from "jstests/libs/query/aggregation_pipeline_utils.js";
import {runPlanStabilityCommands} from "jstests/query_golden/libs/plan_stability_utils.js";
import {withTPCHDataset} from "jstests/libs/query/tpch_dataset.js";

if (!checkSbeRestrictedOrFullyEnabled(db)) {
    jsTest.log.info("Skipping the test because Join Optimization only applies to SBE.");
    quit();
}

if (isSlowBuild(db)) {
    jsTest.log.info("Skipping the test because a sanitizer is active.");
    quit();
}

jsTest.log.info("See README.plan_stability.join_opt.md for more information.");

withTPCHDataset("0.1", (tpch) => {
    runPlanStabilityCommands(tpch, commands);
});

jsTest.log.info("See README.plan_stability.join_opt.md for more information.");
