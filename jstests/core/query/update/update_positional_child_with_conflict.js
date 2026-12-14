// Test that update operations either successfully merges the updates or fails with a
// confict if the document contains an array and the update is modifying by numeric path
// names the matching positional element in the array in the same update as it is
// modifying the positional element.
// @tags: [
//   # The FCV upgrade/downgrade suites run setFCV concurrently, which can interrupt commands
//   # (code 11601) that this test expects to succeed.
//   cannot_run_during_upgrade_downgrade,
//   # validate fails if transactions are used because the collection is never created.
//   does_not_support_transactions,
//   uses_full_validation,
//   # Time series collections do not support indexing array values in measurement fields.
//   exclude_from_timeseries_crud_passthrough,
//   # Primary-driven index builds must have batched writes enabled which config.image_collection
//   # does not support.
//   primary_driven_index_builds_incompatible_with_retryable_writes,
//   # Some of this test's updates don't work on sharded collections prior to version 8.3.
//   # Skip sharded collections to avoid failures in multiversion test suites.
//   assumes_unsharded_collection,
// ]

const coll = db[jsTestName()];
let res;

coll.drop();
assert.commandWorked(coll.insert({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999]}));
// An update where the query matches the 10th element and the update command
// updates the matched element and explicitly the 2nd and 10th element should fail.
assert.commandFailedWithCode(
    coll.update({"a": 999}, {$set: {"a.$": 111, "a.2": 222, "a.10": 333}}, {multi: false}),
    [ErrorCodes.ConflictingUpdateOperators, 13688701],
);
assert.eq({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999]}, coll.findOne({_id: 0}));
res = assert.commandWorked(coll.validate({full: true}));
assert(res.valid);

assert(coll.drop());
assert.commandWorked(coll.insert({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999]}));
// An findAndModify where the query matches the 10th element and the update
// updates the matched element and explicitly the 2nd and 10th element should fail.
assert.commandFailedWithCode(
    coll.runCommand({
        findAndModify: coll.getName(),
        query: {"a": 999},
        update: {$set: {"a.$": 111, "a.2": 222, "a.10": 333}},
    }),
    [ErrorCodes.ConflictingUpdateOperators, 13688701],
);
assert.eq({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999]}, coll.findOne({_id: 0}));
res = assert.commandWorked(coll.validate({full: true}));
assert(res.valid);

assert(coll.drop());
assert.commandWorked(coll.insert({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999], "b": {}}));
// An update where the query matches the 10th element and the update command
// updates an object with the matched field name and the same field explicitly should fail
assert.commandFailedWithCode(
    coll.update({"a": 999}, {$set: {"b.$": 111, "b.2": 222, "b.10": 333}}, {multi: false}),
    [ErrorCodes.ConflictingUpdateOperators, 7693400],
);
assert.eq({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999], "b": {}}, coll.findOne({_id: 0}));
res = assert.commandWorked(coll.validate({full: true}));
assert(res.valid);

assert(coll.drop());
assert.commandWorked(coll.insert({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999], "b": {}}));
// An findAndModify where the query matches the 10th element and the update
// updates an object with the matched field name and the same field explicitly should fail
assert.commandFailedWithCode(
    coll.runCommand({
        findAndModify: coll.getName(),
        query: {"a": 999},
        update: {$set: {"b.$": 111, "b.2": 222, "b.10": 333}},
    }),
    [ErrorCodes.ConflictingUpdateOperators, 7693400],
);
assert.eq({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999], "b": {}}, coll.findOne({_id: 0}));
res = assert.commandWorked(coll.validate({full: true}));
assert(res.valid);

assert(coll.drop());
assert.commandWorked(coll.insert({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999]}));
// An update where the query matches the 10th element and the update pushes to a
// non-existent object with that field name, both explicitly and via the positional
// operator, should fail.
assert.commandFailedWithCode(
    coll.update({a: 999}, {$push: {"c.$": 1, "c.2": 2, "c.10": 3}}, {multi: false}),
    [ErrorCodes.ConflictingUpdateOperators, 13688702],
);
assert.eq({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999]}, coll.findOne({_id: 0}));
res = assert.commandWorked(coll.validate({full: true}));
assert(res.valid);

assert(coll.drop());
assert.commandWorked(coll.insert({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999]}));
// A findAndModify where the query matches the 10th element and the update pushes to a
// non-existent object with that field name, both explicitly and via the positional
// operator, should fail.
assert.commandFailedWithCode(
    coll.runCommand({
        findAndModify: coll.getName(),
        query: {a: 999},
        update: {$push: {"c.$": 1, "c.2": 2, "c.10": 3}},
    }),
    [ErrorCodes.ConflictingUpdateOperators, 13688702],
);
assert.eq({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999]}, coll.findOne({_id: 0}));
res = assert.commandWorked(coll.validate({full: true}));
assert(res.valid);

assert(coll.drop());
assert.commandWorked(coll.insert({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999], "c": []}));
// An update where the query matches the 10th element and the update pushes to an
// empty array at element 10, both explicitly and via the positional operator, should fail.
assert.commandFailedWithCode(
    coll.update({a: 999}, {$push: {"c.$": 1, "c.2": 2, "c.10": 3}}, {multi: false}),
    [ErrorCodes.BadValue, ErrorCodes.ConflictingUpdateOperators],
);
assert.eq({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999], "c": []}, coll.findOne({_id: 0}));
res = assert.commandWorked(coll.validate({full: true}));
assert(res.valid);

assert(coll.drop());
assert.commandWorked(coll.insert({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999], "c": []}));
// A findAndModify where the query matches the 10th element and the update pushes to an
// empty array at element 10, both explicitly and via the positional operator, should fail.
assert.commandFailedWithCode(
    coll.runCommand({
        findAndModify: coll.getName(),
        query: {a: 999},
        update: {$push: {"c.$": 1, "c.2": 2, "c.10": 3}},
    }),
    [ErrorCodes.BadValue, ErrorCodes.ConflictingUpdateOperators],
);
assert.eq({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999], "c": []}, coll.findOne({_id: 0}));
res = assert.commandWorked(coll.validate({full: true}));
assert(res.valid);

assert(coll.drop());
assert.commandWorked(coll.insert({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999], "c": {}}));
// An update where the query matches the 10th element and the update pushes to an
// existing empty object at field "10", both explicitly and via the positional
// operator, should fail.
assert.commandFailedWithCode(
    coll.update({a: 999}, {$push: {"c.$": 1, "c.2": 2, "c.10": 3}}, {multi: false}),
    [ErrorCodes.ConflictingUpdateOperators, 13688702],
);
assert.eq({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999], "c": {}}, coll.findOne({_id: 0}));
res = assert.commandWorked(coll.validate({full: true}));
assert(res.valid);

assert(coll.drop());
assert.commandWorked(coll.insert({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999], "c": {}}));
// A findAndModify where the query matches the 10th element and the update pushes to
// an existing empty object at field "10", both explicitly and via the positional
// operator, should fail.
assert.commandFailedWithCode(
    coll.runCommand({
        findAndModify: coll.getName(),
        query: {a: 999},
        update: {$push: {"c.$": 1, "c.2": 2, "c.10": 3}},
    }),
    [ErrorCodes.ConflictingUpdateOperators, 13688702],
);
assert.eq({_id: 0, "a": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 999], "c": {}}, coll.findOne({_id: 0}));
res = assert.commandWorked(coll.validate({full: true}));
assert(res.valid);

assert(coll.drop());
assert.commandWorked(coll.insert({_id: 0, "a": [0, 1, {"b": 2}, 3, 4, 5, 6, 7, 8, 9, {"b": 999}]}));
// An update where an object is updated both via the positional and explicitly should succeed
// if the updates can be merged.
assert.commandWorked(
    coll.update({"a.b": 999}, {$set: {"a.$.b": 111, "a.2.b": 222, "a.10.c": 333}}, {multi: false}),
);
assert.eq(
    {_id: 0, "a": [0, 1, {"b": 222}, 3, 4, 5, 6, 7, 8, 9, {"b": 111, "c": 333}]},
    coll.findOne({_id: 0}),
);

assert(coll.drop());
assert.commandWorked(coll.insert({_id: 0, "a": [0, 1, {"b": 2}, 3, 4, 5, 6, 7, 8, 9, {"b": 999}]}));
// A findAndModify where an object is updated both via the positional and explicitly should succeed
// if the updates can be merged.
coll.findAndModify({
    query: {"a.b": 999},
    update: {$set: {"a.$.b": 111, "a.2.b": 222, "a.10.c": 333}},
});
assert.eq(
    {_id: 0, "a": [0, 1, {"b": 222}, 3, 4, 5, 6, 7, 8, 9, {"b": 111, "c": 333}]},
    coll.findOne({_id: 0}),
);
