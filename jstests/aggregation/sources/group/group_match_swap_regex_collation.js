/**
 * Asserts that $match with a regex or (other predicate that can ignore collation) is not pushed
 * ahead of $group.
 *
 * @tags: [
 *   assumes_no_implicit_collection_creation_after_drop,
 *   assumes_unsharded_collection,
 *   requires_fcv_91,
 * ]
 */
const caseInsensitive = {locale: "en", strength: 2};

function assertGroupsAreWhole(coll, pipeline, options = {}) {
    const res = coll.aggregate(pipeline, options).toArray();
    res.forEach((group) => assert.eq(2, group.n, {pipeline, res}));
}

const coll = db[jsTestName()];
coll.drop();
assert.commandWorked(db.createCollection(coll.getName(), {collation: caseInsensitive}));
assert.commandWorked(
    coll.insertMany([
        {_id: 1, x: "a", arr: ["a"]},
        {_id: 2, x: "A", arr: ["A"]},
        {_id: 3, x: "b", arr: ["b"]},
        {_id: 4, x: "B", arr: ["B"]},
    ]),
);

const group = {$group: {_id: "$x", n: {$sum: 1}}};

assertGroupsAreWhole(coll, [group, {$match: {_id: {$regex: "^[ab]"}}}]);
assertGroupsAreWhole(coll, [group, {$match: {_id: {$not: /^[AB]/}}}]);
assertGroupsAreWhole(coll, [group, {$match: {$or: [{_id: /^a/}, {_id: /^b/}]}}]);

assertGroupsAreWhole(coll, [group, {$match: {_id: {$in: [/^a/]}}}]);
assertGroupsAreWhole(coll, [group, {$match: {_id: {$in: [/^a/, "zzz"]}}}]);
assertGroupsAreWhole(coll, [group, {$match: {_id: {$nin: [/^[AB]/]}}}]);

assertGroupsAreWhole(coll, [
    {$group: {_id: {k: "$x"}, n: {$sum: 1}}},
    {$match: {"_id.k": /^[ab]/}},
]);
assertGroupsAreWhole(coll, [
    {$group: {_id: {k: "$x", c: "$c"}, n: {$sum: 1}}},
    {$match: {"_id.k": /^[ab]/}},
]);

assertGroupsAreWhole(coll, [
    {$group: {_id: "$arr", n: {$sum: 1}}},
    {$match: {_id: {$elemMatch: {$regex: "^a"}}}},
]);

const schemaColl = db[jsTestName() + "_schema"];
schemaColl.drop();
assert.commandWorked(db.createCollection(schemaColl.getName(), {collation: caseInsensitive}));
assert.commandWorked(
    schemaColl.insertMany([
        {_id: 1, s: "\u00e9", arr: ["a", "A"]},
        {_id: 2, s: "e\u0301", arr: ["A", "A"]},
    ]),
);
const groupS = {$group: {_id: "$s", n: {$sum: 1}}};
assertGroupsAreWhole(schemaColl, [groupS, {$match: {_id: {$_internalSchemaEq: "\u00e9"}}}]);
assertGroupsAreWhole(schemaColl, [groupS, {$match: {_id: {$_internalSchemaMaxLength: 1}}}]);
assertGroupsAreWhole(schemaColl, [
    {$group: {_id: "$arr", n: {$sum: 1}}},
    {$match: {_id: {$_internalSchemaUniqueItems: true}}},
]);

const simpleColl = db[jsTestName() + "_simple"];
simpleColl.drop();
assert.commandWorked(
    simpleColl.insertMany([
        {_id: 1, x: "a"},
        {_id: 2, x: "A"},
    ]),
);
assertGroupsAreWhole(simpleColl, [group, {$match: {_id: /^a/}}], {collation: caseInsensitive});
