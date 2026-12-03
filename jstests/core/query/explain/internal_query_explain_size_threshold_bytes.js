/**
 * Tests that the SBE slots and SBE stages fields of explain respect
 * internalQueryExplainSizeThresholdBytes.
 * @tags: [
 *  uses_explain,
 *  # For simplicity of explain analysis, this test does not run against sharded collections.
 *  assumes_against_mongod_not_mongos,
 *  assumes_standalone_mongod,
 *  assumes_unsharded_collection,
 *  # Refusing to run a test that issues commands that may return different values after a failover
 *  does_not_support_stepdowns,
 *  # Explain for the aggregate command cannot run within a multi-document transaction
 *  does_not_support_transactions,
 *  requires_fcv_82,
 *  # This test sets a server parameter via setParameterOnAllNonConfigNodes. To keep the host list
 *  # consistent, no add/remove shard operations should occur during the test.
 *  assumes_stable_shard_list,
 * ]
 */
import {
    getEngine,
    getQueryPlanner,
    getSingleNodeExplain,
    getWarnings,
} from "jstests/libs/query/analyze_plan.js";
import {checkSbeRestrictedOrFullyEnabled} from "jstests/libs/query/sbe_util.js";
import {setParameterOnAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

const leeway = 32;
const statsTreeWarning = "stats tree exceeded BSON size limit for explain";
const slotBasedPlanWarning = "slotBasedPlan exceeded BSON size limit for explain";
const capWarning = "exceeded explain BSON size cap";

function fitsPlanWarning(winningPlan) {
    jsTestLog("fitsPlanWarning");
    return winningPlan.hasOwnProperty("warning") && winningPlan.warning == slotBasedPlanWarning;
}

function fitsPlanSlotsStageWarning(winningPlan) {
    jsTestLog("fitsPlanSlotsStageWarning");
    return (
        winningPlan.hasOwnProperty("slotBasedPlan") &&
        winningPlan.slotBasedPlan.hasOwnProperty("slots") &&
        !winningPlan.slotBasedPlan.hasOwnProperty("stages") &&
        winningPlan.slotBasedPlan.hasOwnProperty("warning") &&
        winningPlan.slotBasedPlan.warning == capWarning
    );
}

function fitsPlanSlotsStages(winningPlan) {
    jsTestLog("fitsPlanSlotsStages");
    return (
        winningPlan.hasOwnProperty("slotBasedPlan") &&
        winningPlan.slotBasedPlan.hasOwnProperty("slots") &&
        winningPlan.slotBasedPlan.hasOwnProperty("stages") &&
        !winningPlan.slotBasedPlan.hasOwnProperty("warning")
    );
}

const original = assert.commandWorked(
    db.adminCommand({getParameter: 1, "internalQueryExplainSizeThresholdBytes": 1}),
);

try {
    // Increase explain threshold step-by-step.
    for (let size = 501; ; size++) {
        if (!checkSbeRestrictedOrFullyEnabled(db)) {
            // Test is SBE-only.
            break;
        }
        setParameterOnAllNonConfigNodes(
            db.getMongo(),
            "internalQueryExplainSizeThresholdBytes",
            size,
        );
        const coll = db.internal_query_explain_size_threshold_bytes;
        coll.drop();
        assert.commandWorked(coll.insert({_id: 1, a: 1}));
        let orClauses = [];
        for (let i = 0; i < 2; i++) {
            orClauses.push({"a": i});
        }
        const explain = coll
            .explain()
            .aggregate([
                {$match: {"$or": orClauses}},
                {$group: {_id: "$_id"}},
                {$project: {_id: 1, a: 0}},
            ]);
        // Test is SBE-only. Assert the query used SBE as expected.
        assert(getWarnings(explain).length > 0 || getEngine(explain) === "sbe");
        jsTest.log.info("Checking explain");
        let winningPlan = getQueryPlanner(explain).winningPlan;
        let queryPlan = winningPlan.queryPlan;
        let slotBasedPlan = winningPlan.slotBasedPlan;
        jsTest.log.info({
            "size": size,
            "Object.bsonsize(winningPlan)": Object.bsonsize(winningPlan),
            "winningPlan": winningPlan,
        });
        assert(
            fitsPlanWarning(winningPlan) ||
                fitsPlanSlotsStageWarning(winningPlan) ||
                fitsPlanSlotsStages(winningPlan),
        );
        // At very small thresholds, the error messages can cause the explain's BSON size to
        // exceed the threshold. Give ourselves some leeway for the comparison here. The
        // '["..."]' that replaces a 'planSummary' that does not fit adds to the overshoot.
        const elidedSummarySize = friendlyEqual(winningPlan.planSummary, ["..."])
            ? Object.bsonsize({planSummary: ["..."]})
            : 0;
        assert(Object.bsonsize(winningPlan) <= size + leeway + elidedSummarySize);
        if (fitsPlanSlotsStages(winningPlan)) {
            // Everything fits.
            break;
        }
    }
} finally {
    // Reset parameter for other tests.
    setParameterOnAllNonConfigNodes(
        db.getMongo(),
        "internalQueryExplainSizeThresholdBytes",
        original.internalQueryExplainSizeThresholdBytes,
    );
}
