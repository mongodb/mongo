// Correct skipping behavior when $skip is applied after $unwind.  SERVER-6269

const c = db[jsTestName()];
c.drop();

assert.commandWorked(c.insertOne({_id: 0, a: [1, 2, 3]}));
// The unwound a:1 document is skipped, but the remainder are returned.
assert.eq(
    [
        {_id: 0, a: 2},
        {_id: 0, a: 3},
    ],
    c.aggregate({$unwind: "$a"}, {$skip: 1}).toArray(),
);

// Test with two documents. Which elements are skipped depends on the order of the documents, so
// hint $natural to get them in insertion order.
assert.commandWorked(c.insertOne({_id: 1, a: [4, 5, 6]}));
assert.eq(
    [
        {_id: 0, a: 3},
        {_id: 1, a: 4},
        {_id: 1, a: 5},
        {_id: 1, a: 6},
    ],
    c.aggregate([{$unwind: "$a"}, {$skip: 2}], {hint: {$natural: 1}}).toArray(),
);
