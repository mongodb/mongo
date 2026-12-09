/**
 * Tests that an applyOps renameCollection op with a UUID 'dropTarget' may only drop the collection
 * at 'to', matching the renameCollection command. If the UUID names any other collection, the op
 * fails with InvalidOptions, whatever the caller's privileges.
 *
 * @tags: [requires_auth]
 */
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";

const kDbName = "apply_ops_rename_drop_target_uuid";
const kVictim = "victim"; // eve has NO rights on this collection
const kSource = "source";
const kTarget = "target";

describe("applyOps renameCollection with a UUID dropTarget", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({auth: ""});
        const admin = this.conn.getDB("admin");
        assert.commandWorked(admin.runCommand({createUser: "root", pwd: "pwd", roles: ["root"]}));
        assert(admin.auth("root", "pwd"));
        // Unlike root, __system has anyAction on anyResource.
        assert.commandWorked(
            admin.runCommand({createUser: "system", pwd: "pwd", roles: ["__system"]}),
        );

        // eve may rename kSource onto kTarget, dropping kTarget. She has nothing on kVictim.
        assert.commandWorked(
            admin.runCommand({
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
                        actions: [
                            "createCollection",
                            "createIndex",
                            "dropCollection",
                            "find",
                            "insert",
                        ],
                    },
                ],
                roles: [],
            }),
        );
        assert.commandWorked(
            admin.runCommand({
                createUser: "eve",
                pwd: "pwd",
                roles: [{role: "eveRole", db: "admin"}],
            }),
        );
        admin.logout();
    });

    beforeEach(function () {
        assert(this.conn.getDB("admin").auth("root", "pwd"));
        const db = this.conn.getDB(kDbName);
        assert.commandWorked(db.dropDatabase());
        assert.commandWorked(db[kVictim].insert({_id: 0, secret: "do-not-touch"}));
        assert.commandWorked(db[kSource].insert({_id: 0, source: true}));
        assert.commandWorked(db[kTarget].insert({_id: 0, target: true}));
        this.victimUUID = db.getCollectionInfos({name: kVictim})[0].info.uuid;
        this.sourceUUID = db.getCollectionInfos({name: kSource})[0].info.uuid;
        this.targetUUID = db.getCollectionInfos({name: kTarget})[0].info.uuid;
        this.conn.getDB("admin").logout();
    });

    afterEach(function () {
        this.conn.getDB("admin").logout();
    });

    function asUser(conn, user, fn) {
        assert(conn.getDB("admin").auth(user, "pwd"));
        try {
            return fn(conn.getDB(kDbName));
        } finally {
            conn.getDB("admin").logout();
        }
    }

    function renameOp(sourceUUID, dropTarget) {
        return {
            op: "c",
            ns: kDbName + ".$cmd",
            ui: sourceUUID,
            o: {renameCollection: kDbName + "." + kSource, to: kDbName + "." + kTarget, dropTarget},
        };
    }

    function collNames(conn) {
        return asUser(conn, "root", (db) => db.getCollectionNames().sort());
    }

    it("rejects a dropTarget UUID naming a collection other than 'to'", function () {
        const res = asUser(this.conn, "eve", (db) =>
            db.runCommand({applyOps: [renameOp(this.sourceUUID, this.victimUUID)]}),
        );
        assert.commandFailedWithCode(res, ErrorCodes.InvalidOptions);
        assert.eq(collNames(this.conn), [kSource, kTarget, kVictim]);
    });

    it("rejects a dropTarget UUID naming another collection when the source does not exist", function () {
        // A rename whose source does not exist is applied as a drop of the dropTarget.
        asUser(this.conn, "root", (db) => assert(db[kSource].drop()));
        const res = asUser(this.conn, "eve", (db) =>
            db.runCommand({applyOps: [renameOp(UUID(), this.victimUUID)]}),
        );
        assert.commandFailedWithCode(res, ErrorCodes.InvalidOptions);
        assert.eq(collNames(this.conn), [kTarget, kVictim]);
    });

    it("drops 'to' when the dropTarget UUID names the collection at 'to'", function () {
        const res = asUser(this.conn, "eve", (db) =>
            db.runCommand({applyOps: [renameOp(this.sourceUUID, this.targetUUID)]}),
        );
        assert.commandWorked(res);
        assert.eq(collNames(this.conn), [kTarget, kVictim]);
        asUser(this.conn, "root", (db) =>
            assert.eq(db[kTarget].find().toArray(), [{_id: 0, source: true}]),
        );
    });

    it("allows a dropTarget UUID naming no collection", function () {
        const res = asUser(this.conn, "eve", (db) =>
            db.runCommand({applyOps: [renameOp(this.sourceUUID, UUID())]}),
        );
        assert.commandWorked(res);
        const names = collNames(this.conn);
        assert(!names.includes(kSource), "source should be renamed", {names});
        assert(names.includes(kVictim), "victim must remain untouched", {names});
        asUser(this.conn, "root", (db) =>
            assert.eq(db[kTarget].find().toArray(), [{_id: 0, source: true}]),
        );
    });

    it("rejects a dropTarget UUID naming another collection for root", function () {
        const res = asUser(this.conn, "root", (db) =>
            db.runCommand({applyOps: [renameOp(this.sourceUUID, this.victimUUID)]}),
        );
        assert.commandFailedWithCode(res, ErrorCodes.InvalidOptions);
        assert.eq(collNames(this.conn), [kSource, kTarget, kVictim]);
    });

    it("rejects a dropTarget UUID naming another collection for anyAction on anyResource", function () {
        const res = asUser(this.conn, "system", (db) =>
            db.runCommand({applyOps: [renameOp(this.sourceUUID, this.victimUUID)]}),
        );
        assert.commandFailedWithCode(res, ErrorCodes.InvalidOptions);
        assert.eq(collNames(this.conn), [kSource, kTarget, kVictim]);
    });

    after(function () {
        MongoRunner.stopMongod(this.conn);
    });
});
