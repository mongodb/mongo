/**
 * Tests that with featureFlagCollscansInSbe, a find layer collscan or collscan-sort over a collection
 * with at least 1000 records is executed in SBE, and in classic without it.
 *
 * @tags: [
 *   uses_explain,
 *   multiversion_incompatible,
 *   assumes_standalone_mongod,
 *   requires_pipeline_optimization,
 * ]
 */
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {getEngine} from "jstests/libs/query/analyze_plan.js";
import {checkSbeRestricted} from "jstests/libs/query/sbe_util.js";

// Under forceClassicEngine or with SBE fully enabled, the flag doesn't change which engine is used.
if (!checkSbeRestricted(db)) {
    jsTest.log.info("Skipping test because SBE is not in its default restricted mode");
    quit();
}

const collscansInSbe = FeatureFlagUtil.isPresentAndEnabled(db, "CollscansInSbe");

function makeDocs(numDocs) {
    return Array.from({length: numDocs}, (_, i) => ({a: i, b: i, c: i}));
}

const coll = db[jsTestName()];
assert(coll.drop());
assert.commandWorked(coll.insert(makeDocs(10000)));
assert.commandWorked(coll.createIndex({a: 1}));

const smallColl = db[jsTestName() + "_small"];
assert(smallColl.drop());
assert.commandWorked(smallColl.insert(makeDocs(500)));

function assertSbe(pipeline, expectedClassicStages, collection = coll) {
    const explain = collection.explain().aggregate(pipeline);
    assert.eq(getEngine(explain), "sbe", "Expected SBE", {pipeline, explain});
    // The first stage is the $cursor holding the SBE plan.
    const classicStages = (explain.stages || []).slice(1).map((stage) => Object.keys(stage)[0]);
    assert.eq(classicStages, expectedClassicStages, "Unexpected classic stages", {
        pipeline,
        explain,
    });
}

function assertClassic(explain) {
    assert.eq(getEngine(explain), "classic", "Expected classic", {explain});
}

function assertCollScanFindLayer(pipeline, expectedClassicStages) {
    if (collscansInSbe) {
        assertSbe(pipeline, expectedClassicStages);
    } else {
        assertClassic(coll.explain().aggregate(pipeline));
    }
}

// A COLLSCAN or SORT over a COLLSCAN runs in SBE.
assertCollScanFindLayer([{$match: {c: 1}}], []);
assertCollScanFindLayer([{$match: {c: 1}}, {$sort: {c: 1}}], []);

// A $limit after a $sort is absorbed into the SORT, so the find layer is still SORT over COLLSCAN.
assertCollScanFindLayer([{$match: {c: 1}}, {$sort: {c: 1}}, {$limit: 1}], []);

// The find layer runs in SBE on its own, under stages that stay in classic.
assertCollScanFindLayer([{$match: {c: 1}}, {$addFields: {d: 1}}], ["$addFields"]);
assertCollScanFindLayer([{$match: {c: 1}}, {$sort: {c: 1}}, {$addFields: {d: 1}}], ["$addFields"]);

// A stage pushed down to SBE is still the top of the SBE plan.
assertSbe([{$match: {c: 1}}, {$group: {_id: "$c"}}], []);

// Other find layers stay in classic: a projection, an index scan or a backward collection scan.
assertClassic(coll.explain().aggregate([{$project: {b: 0}}]));
assertClassic(coll.explain().aggregate([{$match: {c: 1}}, {$sort: {c: 1}}, {$project: {b: 0}}]));
assertClassic(coll.explain().aggregate([{$match: {a: 1}}]));
assertClassic(coll.find({c: 1}).sort({$natural: -1}).explain());

// On a collection with fewer than 1000 records the find layer stays in classic, but a stage pushed
// down to SBE still takes it along.
assertClassic(smallColl.explain().aggregate([{$match: {c: 1}}]));
assertClassic(smallColl.explain().aggregate([{$match: {c: 1}}, {$sort: {c: 1}}]));
assertSbe([{$match: {c: 1}}, {$group: {_id: "$c"}}], [], smallColl);
