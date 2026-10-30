/**
 * Tests that a $rankFusion input pipeline whose $match is an _id point query does not take the
 * express path. The express executor does not honor the sort key metadata request that the
 * desugared $rank depends on, so taking it would trip tassert 9973200 ("Attempt to get sort key
 * which has not been populated").
 *
 * @tags: [
 *   featureFlagRankFusionBasic,
 *   featureFlagRankFusionFull
 * ]
 */
import {getWinningPlanFromExplain, planHasStage} from "jstests/libs/analyze_plan.js";

const coll = db[jsTestName()];
coll.drop();

assert.commandWorked(coll.insertMany([{_id: 1, t: "a"}, {_id: 2, t: "b"}]));

// Each input pipeline is a bare _id equality plus a $sort, which is what makes it eligible for the
// express executor. $rankFusion flags the $sort to output sort key metadata, and pipeline_d pushes
// the $sort down into the query layer as a find sort, leaving only the kSortKey metadata
// dependency behind.
const pipeline = [{
    $rankFusion: {
        input: {
            pipelines: {
                one: [{$match: {_id: 1}}, {$sort: {_id: 1}}],
                two: [{$match: {_id: 2}}, {$sort: {_id: 1}}],
            }
        }
    }
}];

// Check the command works.
const results = coll.aggregate(pipeline).toArray();
assert.eq(2, results.length, results);
assert.sameMembers([{_id: 1, t: "a"}, {_id: 2, t: "b"}], results);

// The input pipelines must be planned with a sort key generator rather than as express queries.
const explain = assert.commandWorked(coll.explain().aggregate(pipeline));
const winningPlan = getWinningPlanFromExplain(explain);
assert(planHasStage(db, winningPlan, "SORT_KEY_GENERATOR"),
       () => "expected a SORT_KEY_GENERATOR, got " + tojson(winningPlan));

// The remaining input pipelines are nested inside $unionWith sub-pipeline explains, whose shape
// varies by topology, so just assert that no part of the plan took an express path.
const explainStr = tojson(explain);
assert(!explainStr.includes("EXPRESS"),
       () => "expected no express plan anywhere in the explain, got " + explainStr);
