/**
 * splitVector and analyzeShardKey embed literal stored document values in their replies, so a caller
 * without read privileges on the namespace must not be able to run them. Each asserts that a user
 * holding only the command's own action -- and no ActionType::find -- is refused, and that adding
 * 'find' both admits the caller and yields verbatim stored values.
 *
 * Runs against both a replica set and a mongos. The router and shard implementations authorize
 * separately, and mongos forwards to the shard with internal authorization, so the shard-side check
 * cannot stand in for the router-side one.
 *
 * @tags: [
 *   requires_replication,
 *   requires_sharding,
 *   # The commands only require ActionType::find as of this change, so older binaries return
 *   # stored values to a caller without it and the negative assertions below fail.
 *   multiversion_incompatible,
 * ]
 */
import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

// A session permits only one authenticated user per connection.
TestData.disableImplicitSessions = true;

const keyFile = "jstests/libs/key1";
const dbName = "secretdb";
const collName = "patients";
const ns = dbName + "." + collName;
const secrets = Array.from({length: 500}, (_, i) => "SSN-" + (100000 + i * 7));

// analyzeShardKey fails if the shard key lacks the cardinality to fill this many ranges. Lowered so
// a small test collection suffices.
const setParameter = {analyzeShardKeyNumRanges: 10};

function testRequiresFind(topology, startFixture) {
    describe(topology + ": splitVector and analyzeShardKey require ActionType::find", function () {
        before(function () {
            const fixture = startFixture();
            this.stopFixture = fixture.stop;
            this.conn = fixture.conn;
            this.adminDB = this.conn.getDB("admin");

            // asCluster authenticates with the key file and logs out when it returns, so setup
            // leaves no privileged session behind. It accepts a mongos as well as a primary.
            authutil.asCluster(this.conn, keyFile, () => {
                const coll = this.conn.getDB(dbName)[collName];
                const bulk = coll.initializeUnorderedBulkOp();
                for (let ssn of secrets) {
                    // Padded so the collection exceeds splitVector's 1MB minimum chunk size by
                    // enough to yield several split points.
                    bulk.insert({ssn: ssn, padding: "x".repeat(10 * 1024)});
                }
                assert.commandWorked(bulk.execute());
                assert.commandWorked(coll.createIndex({ssn: 1}));

                const resource = {db: dbName, collection: collName};
                for (let action of ["splitVector", "analyzeShardKey"]) {
                    for (let {suffix, actions} of [
                        {suffix: "Only", actions: [action]},
                        {suffix: "AndFind", actions: [action, "find"]},
                    ]) {
                        this.adminDB.createRole({
                            role: action + suffix,
                            roles: [],
                            privileges: [{resource, actions}],
                        });
                        this.adminDB.createUser({
                            user: action + suffix + "User",
                            pwd: "pwd",
                            roles: [{role: action + suffix, db: "admin"}],
                        });
                    }
                }
            });

            this.authAsUserWithoutFind = (action) => {
                assert(this.adminDB.auth(action + "OnlyUser", "pwd"));
                const db = this.conn.getDB(dbName);
                for (let cmd of [
                    {find: collName, filter: {}},
                    {aggregate: collName, pipeline: [], cursor: {}},
                    {count: collName},
                    {distinct: collName, key: "ssn"},
                ]) {
                    assert.commandFailedWithCode(
                        db.runCommand(cmd),
                        ErrorCodes.Unauthorized,
                        "cmd",
                        {cmd},
                    );
                }
                return db;
            };

            this.authAsUserWithFind = (action) => {
                assert(this.adminDB.auth(action + "AndFindUser", "pwd"));
                const db = this.conn.getDB(dbName);
                assert.commandWorked(db.runCommand({find: collName, filter: {}, limit: 1}));
                return db;
            };

            this.assertStoredValues = (command, values) => {
                assert.gt(values.length, 0, command + " returned no values", {command});
                for (let value of values) {
                    assert.contains(value, secrets, command + " returned a non-stored value", {
                        value,
                    });
                }
            };
        });

        afterEach(function () {
            this.adminDB.logout();
        });

        after(function () {
            this.stopFixture();
        });

        it("splitVector does not return stored key values without find", function () {
            const db = this.authAsUserWithoutFind("splitVector");

            assert.commandFailedWithCode(
                db.runCommand({
                    splitVector: ns,
                    keyPattern: {ssn: 1},
                    maxChunkSizeBytes: 1024 * 1024,
                }),
                ErrorCodes.Unauthorized,
            );
        });

        it("analyzeShardKey does not return stored key values without find", function () {
            this.authAsUserWithoutFind("analyzeShardKey");

            assert.commandFailedWithCode(
                this.adminDB.runCommand({
                    analyzeShardKey: ns,
                    key: {ssn: 1},
                    keyCharacteristics: true,
                }),
                ErrorCodes.Unauthorized,
            );
        });

        it("splitVector returns stored key values with find", function () {
            const db = this.authAsUserWithFind("splitVector");

            const res = assert.commandWorked(
                db.runCommand({
                    splitVector: ns,
                    keyPattern: {ssn: 1},
                    maxChunkSizeBytes: 1024 * 1024,
                }),
            );
            this.assertStoredValues(
                "splitVector",
                res.splitKeys.map((key) => key.ssn),
            );
        });

        it("analyzeShardKey returns stored key values with find", function () {
            this.authAsUserWithFind("analyzeShardKey");

            const res = assert.commandWorked(
                this.adminDB.runCommand({
                    analyzeShardKey: ns,
                    key: {ssn: 1},
                    keyCharacteristics: true,
                }),
            );
            this.assertStoredValues(
                "analyzeShardKey",
                res.keyCharacteristics.mostCommonValues.map((entry) => entry.value.ssn),
            );
        });
    });
}

testRequiresFind("replica set", () => {
    const rst = new ReplSetTest({nodes: 1, keyFile: keyFile, nodeOptions: {setParameter}});
    rst.startSet();
    rst.initiate();
    return {conn: rst.getPrimary(), stop: () => rst.stopSet()};
});

testRequiresFind("sharded cluster", () => {
    const st = new ShardingTest({
        shards: 1,
        keyFile: keyFile,
        other: {rsOptions: {setParameter}, mongosOptions: {setParameter}},
    });
    return {conn: st.s, stop: () => st.stop()};
});
