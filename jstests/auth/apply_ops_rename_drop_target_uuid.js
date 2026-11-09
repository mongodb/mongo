/**
 * Tests that an applyOps renameCollection op with a UUID 'dropTarget' may only drop the collection
 * at 'to', matching the renameCollection command. If the UUID names any other collection, the op
 * fails with InvalidOptions, whatever the caller's privileges.
 *
 * @tags: [requires_auth]
 */
(function() {
"use strict";

const kDbName = "apply_ops_rename_drop_target_uuid";
const kVictim = "victim";  // eve has NO rights on this collection
const kSource = "source";
const kTarget = "target";

const conn = MongoRunner.runMongod({auth: ""});
const admin = conn.getDB("admin");
assert.commandWorked(admin.runCommand({createUser: "root", pwd: "pwd", roles: ["root"]}));
assert(admin.auth("root", "pwd"));
// Unlike root, __system has anyAction on anyResource.
assert.commandWorked(admin.runCommand({createUser: "system", pwd: "pwd", roles: ["__system"]}));

// eve may rename kSource onto kTarget, dropping kTarget. She has nothing on kVictim.
assert.commandWorked(admin.runCommand({
    createRole: "eveRole",
    privileges: [
        {resource: {cluster: true}, actions: ["applyOps", "useUUID"]},
        {
            resource: {db: kDbName, collection: ""},
            actions: ["listCollections", "renameCollectionSameDB"],
        },
        {
            resource: {db: kDbName, collection: kSource},
            actions: ["dropCollection", "find", "insert"],
        },
        {
            resource: {db: kDbName, collection: kTarget},
            actions: ["createCollection", "createIndex", "dropCollection", "find", "insert"],
        },
    ],
    roles: [],
}));
assert.commandWorked(
    admin.runCommand({createUser: "eve", pwd: "pwd", roles: [{role: "eveRole", db: "admin"}]}));
admin.logout();

function asUser(user, fn) {
    assert(admin.auth(user, "pwd"));
    try {
        return fn(conn.getDB(kDbName));
    } finally {
        admin.logout();
    }
}

function getUUID(db, collName) {
    return db.getCollectionInfos({name: collName})[0].info.uuid;
}

// Recreates the fixture collections and returns their UUIDs.
function resetFixture() {
    return asUser("root", (db) => {
        assert.commandWorked(db.dropDatabase());
        assert.commandWorked(db[kVictim].insert({_id: 0, secret: "do-not-touch"}));
        assert.commandWorked(db[kSource].insert({_id: 0, source: true}));
        assert.commandWorked(db[kTarget].insert({_id: 0, target: true}));
        return {
            victim: getUUID(db, kVictim),
            source: getUUID(db, kSource),
            target: getUUID(db, kTarget),
        };
    });
}

function renameOp(sourceUUID, dropTarget) {
    return {
        op: "c",
        ns: kDbName + ".$cmd",
        ui: sourceUUID,
        o: {
            renameCollection: kDbName + "." + kSource,
            to: kDbName + "." + kTarget,
            dropTarget: dropTarget
        },
    };
}

function collNames() {
    return asUser("root", (db) => db.getCollectionNames().sort());
}

function runTest(name, fn) {
    jsTest.log("Running test: " + name);
    fn(resetFixture());
}

runTest("rejects a dropTarget UUID naming a collection other than 'to'", function(uuids) {
    const res = asUser(
        "eve", (db) => db.runCommand({applyOps: [renameOp(uuids.source, uuids.victim)]}));
    assert.commandFailedWithCode(res, ErrorCodes.InvalidOptions);
    assert.eq(collNames(), [kSource, kTarget, kVictim]);
});

runTest("rejects a dropTarget UUID naming another collection when the source does not exist",
        function(uuids) {
            // A rename whose source does not exist is applied as a drop of the dropTarget.
            asUser("root", (db) => assert(db[kSource].drop()));
            const res = asUser(
                "eve", (db) => db.runCommand({applyOps: [renameOp(UUID(), uuids.victim)]}));
            assert.commandFailedWithCode(res, ErrorCodes.InvalidOptions);
            assert.eq(collNames(), [kTarget, kVictim]);
        });

runTest("drops 'to' when the dropTarget UUID names the collection at 'to'", function(uuids) {
    const res = asUser(
        "eve", (db) => db.runCommand({applyOps: [renameOp(uuids.source, uuids.target)]}));
    assert.commandWorked(res);
    assert.eq(collNames(), [kTarget, kVictim]);
    asUser("root", (db) => assert.eq(db[kTarget].find().toArray(), [{_id: 0, source: true}]));
});

runTest("allows a dropTarget UUID naming no collection", function(uuids) {
    const res =
        asUser("eve", (db) => db.runCommand({applyOps: [renameOp(uuids.source, UUID())]}));
    assert.commandWorked(res);
    const names = collNames();
    assert(!names.includes(kSource), "source should be renamed: " + tojson(names));
    assert(names.includes(kVictim), "victim must remain untouched: " + tojson(names));
    asUser("root", (db) => assert.eq(db[kTarget].find().toArray(), [{_id: 0, source: true}]));
});

runTest("rejects a dropTarget UUID naming another collection for root", function(uuids) {
    const res = asUser(
        "root", (db) => db.runCommand({applyOps: [renameOp(uuids.source, uuids.victim)]}));
    assert.commandFailedWithCode(res, ErrorCodes.InvalidOptions);
    assert.eq(collNames(), [kSource, kTarget, kVictim]);
});

runTest("rejects a dropTarget UUID naming another collection for anyAction on anyResource",
        function(uuids) {
            const res = asUser(
                "system",
                (db) => db.runCommand({applyOps: [renameOp(uuids.source, uuids.victim)]}));
            assert.commandFailedWithCode(res, ErrorCodes.InvalidOptions);
            assert.eq(collNames(), [kSource, kTarget, kVictim]);
        });

// anyAction on anyResource skips the per-op renameCollection parse that would validate 'to'.
runTest("rejects a non-string 'to' with a UUID dropTarget", function(uuids) {
    const op = renameOp(uuids.source, uuids.victim);
    op.o.to = 0;
    const res = asUser("system", (db) => db.runCommand({applyOps: [op]}));
    assert.commandFailedWithCode(res, ErrorCodes.TypeMismatch);
    assert.eq(collNames(), [kSource, kTarget, kVictim]);
});

runTest("rejects a missing 'to' with a UUID dropTarget", function(uuids) {
    const op = renameOp(uuids.source, uuids.victim);
    delete op.o.to;
    const res = asUser("system", (db) => db.runCommand({applyOps: [op]}));
    // The renameCollection IDL parse rejects a missing 'to' before the dropTarget check can.
    assert.commandFailedWithCode(res, [ErrorCodes.IDLFailedToParse, ErrorCodes.TypeMismatch]);
    assert.eq(collNames(), [kSource, kTarget, kVictim]);
});

MongoRunner.stopMongod(conn);
})();
