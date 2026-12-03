/**
 * Tests explain's winningPlan.planSummary of single-collection plans. The summary is the same for
 * every query engine, so all variants share the expected output.
 */
import {code, codeOneLine, line, section, subSection} from "jstests/libs/query/pretty_md.js";

const coll = db[jsTestName()];
coll.drop();

const docs = [];
for (let i = 0; i < 100; i++) {
    docs.push({_id: i, a: i % 10, b: i % 7, c: i, d: i % 5, e: i % 3});
}
assert.commandWorked(coll.insertMany(docs));
const indexes = [{a: 1}, {b: 1}, {d: 1, c: 1}, {e: 1, c: 1}, {t: "text"}];
for (const keyPattern of indexes) {
    assert.commandWorked(coll.createIndex(keyPattern));
}

section("Collection setup");
line("100 documents of the form");
code(tojson(docs[0]));
line("Indexes");
code(tojson(indexes));

/**
 * Prints the planSummary of the explain of 'cmd'. 'queryKnobs' are set through query settings.
 */
function outputPlanSummary(title, cmd, queryKnobs) {
    subSection(title);
    if (queryKnobs) {
        cmd = {...cmd, querySettings: {queryKnobs}};
    }
    codeOneLine(cmd);
    const explain = assert.commandWorked(db.runCommand({explain: cmd, verbosity: "queryPlanner"}));
    const queryPlanner = explain.queryPlanner ?? explain.stages[0].$cursor.queryPlanner;
    code(tojson(queryPlanner.winningPlan.planSummary));
}

section("Scans");
outputPlanSummary("Collection scan", {find: coll.getName(), filter: {}});
outputPlanSummary("Index scan", {find: coll.getName(), filter: {a: 1}});
outputPlanSummary("Count scan", {count: coll.getName(), query: {a: 1}});
outputPlanSummary("Distinct scan", {distinct: coll.getName(), key: "a"});
outputPlanSummary("Aggregation", {
    aggregate: coll.getName(),
    pipeline: [{$match: {a: 1}}, {$group: {_id: "$b"}}],
    cursor: {},
});

section("Express");
outputPlanSummary("Find", {find: coll.getName(), filter: {_id: 1}});
outputPlanSummary("Update", {
    update: coll.getName(),
    updates: [{q: {_id: 1}, u: {$set: {f: 1}}}],
});
outputPlanSummary("Delete", {delete: coll.getName(), deletes: [{q: {_id: 1}, limit: 1}]});

section("Index unions and intersections");
outputPlanSummary("Index union", {find: coll.getName(), filter: {$or: [{a: 1}, {b: 1}]}});
outputPlanSummary("Sorted index union", {
    find: coll.getName(),
    filter: {$or: [{d: 1}, {e: 1}]},
    sort: {c: 1},
});
outputPlanSummary(
    "Index union of a sorted index intersection",
    {find: coll.getName(), filter: {$or: [{a: 1, b: 1}, {b: 2}]}},
    {forceIntersectionPlans: true, plannerEnableSortIndexIntersection: true},
);
outputPlanSummary(
    "Hashed index intersection",
    {find: coll.getName(), filter: {a: {$gt: 1}, b: {$gt: 1}}},
    {forceIntersectionPlans: true, plannerEnableHashIntersection: true},
);
outputPlanSummary("Scored text index union", {
    find: coll.getName(),
    filter: {$text: {$search: "foo bar"}},
    projection: {score: {$meta: "textScore"}},
});
