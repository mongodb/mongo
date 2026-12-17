/**
 * Verifies that a WT_ROLLBACK at commit_transaction due to WT_STEP_DOWN is retried for CRUD operations.
 * Uses the WTStepDownRollbackAtCommit failpoint to simulate the error.
 *
 * @tags: [requires_wiredtiger]
 */
const conn = MongoRunner.runMongod();
const db = conn.getDB("test");
const coll = db.getCollection("wt_rollback_commit");
assert.commandWorked(db.createCollection(coll.getName()));

function assertWriteRetried(command, comment) {
    const configureFailPoint = "WTStepDownRollbackAtCommit";
    const enabled = assert.commandWorked(
        conn.adminCommand({configureFailPoint, mode: {times: 1}, data: {comment}}),
    );
    assert.commandWorked(db.runCommand({...command, comment}));
    const disabled = assert.commandWorked(conn.adminCommand({configureFailPoint, mode: "off"}));

    // The command succeeded even though its commit hit the fail point once.
    assert.eq(disabled.count, enabled.count + 1, comment);
}

// Insert: fail once on commit, then succeed on retry.
assertWriteRetried(
    {insert: coll.getName(), documents: [{_id: 1, x: "inserted"}]},
    "insert rollback",
);
assert.eq(coll.findOne({_id: 1}).x, "inserted");

// Update: fail once on commit, then succeed on retry.
assertWriteRetried(
    {update: coll.getName(), updates: [{q: {_id: 1}, u: {$set: {x: "updated"}}}]},
    "update rollback",
);
assert.eq(coll.findOne({_id: 1}).x, "updated");

// Delete: fail once on commit, then succeed on retry.
assertWriteRetried({delete: coll.getName(), deletes: [{q: {_id: 1}, limit: 1}]}, "delete rollback");
assert.eq(coll.findOne({_id: 1}), null);

MongoRunner.stopMongod(conn);
