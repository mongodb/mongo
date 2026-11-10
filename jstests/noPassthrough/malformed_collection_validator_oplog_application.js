/**
 * SERVER-134863: a validator may be well formed on the binary version that wrote it but not on
 * the applying one. Oplog application tolerates such entries, the same way startup does; the
 * collection keeps the malformed validator so writes to it are rejected (fail closed) rather than
 * allowed unvalidated.
 *
 * @tags: [requires_replication]
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";

// Invalid because '*' is a quantifier that does not follow a repeatable item.
const malformedValidator = {
    email: {$regex: "^*"}
};

function assertOplogAppliedAndNodesAlive(rst) {
    rst.awaitReplication();
    rst.nodes.forEach((node) => assert.commandWorked(node.getDB("admin").runCommand({ping: 1})));
}

(function testOplogApplication() {
    const rst = new ReplSetTest({nodes: 2});
    rst.startSet();
    rst.initiate();
    const primary = rst.getPrimary();
    const db = primary.getDB(jsTestName());
    const failPoint = configureFailPoint(primary, "allowSettingMalformedCollectionValidators");

    jsTestLog("collMod oplog entry with a malformed validator");
    assert.commandWorked(db.createCollection("collmodColl"));
    assert.commandWorked(db.runCommand({collMod: "collmodColl", validator: malformedValidator}));
    assertOplogAppliedAndNodesAlive(rst);

    jsTestLog("create oplog entry with a malformed validator");
    assert.commandWorked(db.createCollection("createColl", {validator: malformedValidator}));
    assertOplogAppliedAndNodesAlive(rst);

    jsTestLog("collMod that re-parses a malformed validator");
    // Changing only the validation level or action re-parses the stored validator.
    assert.commandWorked(db.runCommand({collMod: "collmodColl", validationLevel: "moderate"}));
    assertOplogAppliedAndNodesAlive(rst);
    assert.commandWorked(db.runCommand({collMod: "collmodColl", validationAction: "warn"}));
    assertOplogAppliedAndNodesAlive(rst);

    jsTestLog("create with a malformed validator inside a transaction");
    const session = primary.startSession();
    const sessionDb = session.getDatabase(db.getName());
    try {
        session.startTransaction();
        assert.commandWorked(sessionDb.createCollection("txnColl", {validator: malformedValidator}));
        session.commitTransaction();
    } finally {
        session.endSession();
    }
    assertOplogAppliedAndNodesAlive(rst);

    jsTestLog("malformed validator entries during initial sync");
    assert.commandWorked(db.createCollection("initialSyncColl", {validator: malformedValidator}));
    rst.awaitReplication();
    const initialSyncNode = rst.add({});
    rst.reInitiate();
    rst.awaitSecondaryNodes();
    assertOplogAppliedAndNodesAlive(rst);

    assert.docEq(initialSyncNode.getDB(db.getName()).getCollectionInfos({name: "initialSyncColl"})[0].options.validator,
                 malformedValidator);
    try {
        failPoint.off();
    } finally {
        rst.stopSet();
    }
})();
