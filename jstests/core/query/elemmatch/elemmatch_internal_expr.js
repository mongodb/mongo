/**
 * Tests $_internalExpr* comparisons under value and object $elemMatch. The $group stage lets the
 * whole query run in SBE, which used to fail with error 40353 for value $elemMatch, and to compare
 * the root document's field instead of the array element's for object $elemMatch.
 * @tags: [
 *   requires_fcv_91,
 * ]
 */
const coll = db[jsTestName()];
coll.drop();

assert.commandWorked(
    coll.insertMany([
        {_id: 0, a: [1, 2], b: 5},
        {_id: 1, a: [{b: 1}], b: 5},
        {_id: 2, a: [{b: 2}], b: 1},
        {_id: 3, a: [{b: [7]}]},
        {_id: 4, a: [[{b: 1}]], b: 1},
        {_id: 5, a: [[3]]},
    ]),
);

function matchingIds(match) {
    const res = coll
        .aggregate([{$match: match}, {$group: {_id: null, ids: {$push: "$_id"}}}])
        .toArray();
    return res.length === 0 ? [] : res[0].ids.sort((x, y) => x - y);
}

// Object $elemMatch compares the array element's "b", not the root document's. An array "b" always
// matches, and an array element has no "b".
assert.eq(matchingIds({a: {$elemMatch: {b: {$_internalExprEq: 1}}}}), [1, 3]);
assert.eq(matchingIds({a: {$elemMatch: {b: {$_internalExprGte: 5}}}}), [3]);
assert.eq(matchingIds({a: {$elemMatch: {b: {$_internalExprLt: 0}}}}), [3, 4, 5]);

// Value $elemMatch compares each array element. An array element always matches.
assert.eq(matchingIds({a: {$elemMatch: {$_internalExprEq: 2}}}), [0, 4, 5]);
assert.eq(matchingIds({a: {$elemMatch: {$not: {$_internalExprLte: 1}}}}), [0, 1, 2, 3]);
