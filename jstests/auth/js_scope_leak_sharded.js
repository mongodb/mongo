/**
 * Regression test for a JavaScript scope-isolation on sharded clusters.
 *
 * @tags: [
 *   requires_scripting,
 *   requires_sharding,
 * ]
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

// Each user needs its own connection, so don't share an implicit session between them.
TestData.disableImplicitSessions = true;

const kSecret = "s3cr3t";

describe("$where scope isolation between two users on a sharded cluster", function () {
    let st;
    let attackerColl, victimColl;

    before(function () {
        // A single shard is enough: both users' $where runs on that shard's mongod as __system,
        // sharing one scope pool. The split/fan-out across multiple shards is irrelevant here.
        st = new ShardingTest({shards: 1, keyFile: "jstests/libs/key1"});

        const admin = st.s.getDB("admin");
        admin.createUser({user: "admin", pwd: "pwd", roles: ["root"]});
        assert(admin.auth("admin", "pwd"));
        assert.commandWorked(admin.runCommand({shardCollection: "test.foo", key: {_id: 1}}));

        const test = st.s.getDB("test");
        test.createUser({user: "attacker", pwd: "pwd", roles: jsTest.basicUserRoles});
        test.createUser({user: "victim", pwd: "pwd", roles: jsTest.basicUserRoles});
        assert.commandWorked(test.foo.insert({_id: 1, secret: kSecret}));
        admin.logout();

        // One connection (and scope identity) per user, both pointed at the same mongos.
        attackerColl = new Mongo(st.s.host).getDB("test").foo;
        assert(attackerColl.getDB().auth("attacker", "pwd"));
        victimColl = new Mongo(st.s.host).getDB("test").foo;
        assert(victimColl.getDB().auth("victim", "pwd"));
    });

    after(function () {
        st.stop();
    });

    it("one user cannot capture another user's documents via a persisted $where hook", function () {
        // The attacker replaces the shared parse helper so that every function compiled afterwards
        // stashes the document it is evaluated against into a global slot ('stolen'). The helper is
        // reachable via Function(), is configurable, and is not restored by the per-request reset,
        // so the hook persists into other users' requests.
        const installHook = function () {
            const g = hex_md5.constructor("return globalThis")();
            const original = g.__parseJSFunctionOrExpression;
            Object.defineProperty(g, "__parseJSFunctionOrExpression", {
                configurable: true,
                value: function (source) {
                    const compiled = original(source);
                    // Capture the first document any later predicate runs against, then stop (so
                    // the attacker's own read-back below does not overwrite the captured value).
                    return (
                        'function(){const g=hex_md5.constructor("return globalThis")();' +
                        "if(g.stolen===undefined&&this&&this.secret!==undefined){g.stolen=this.secret}" +
                        "return (" +
                        compiled +
                        ").apply(this,arguments)}"
                    );
                },
            });
            return true;
        };
        attackerColl.find({$where: installHook}).itcount();

        // The victim queries its own document; its predicate is compiled through the poisoned helper.
        victimColl.find({$where: () => true}).itcount();

        // The attacker reads back what, if anything, leaked across the user boundary.
        const leakedCount = attackerColl
            .find({
                $where: function () {
                    return hex_md5.constructor("return globalThis")().stolen === "s3cr3t";
                },
            })
            .itcount();
        assert.eq(
            0,
            leakedCount,
            "attacker captured the victim's document across the user boundary",
        );
    });

    // Both users' operations run on the shard as the internal user, so only keying $where scopes by
    // the impersonated user keeps one user's JavaScript state from reaching the other. Repeat to
    // catch any scope reused between them.
    it("a global set by one user's $where is not visible to another user's $where", function () {
        for (let i = 0; i < 10; ++i) {
            assert.eq(
                1,
                attackerColl
                    .find({$where: "globalThis._attackerSecret = 'secret'; return true;"})
                    .itcount(),
            );
            assert.eq(
                0,
                victimColl
                    .find({$where: "return typeof globalThis._attackerSecret !== 'undefined';"})
                    .itcount(),
                "the victim's $where saw a global set by the attacker's",
                {i},
            );
        }
    });

    it("a global set by one user's $function is not visible to another user's", function () {
        const setGlobal = function () {
            globalThis._attackerFunctionSecret = "secret";
            return 1;
        };
        const seesGlobal = function () {
            return typeof globalThis._attackerFunctionSecret !== "undefined";
        };
        for (let i = 0; i < 10; ++i) {
            attackerColl
                .aggregate([
                    {$addFields: {_: {$function: {body: setGlobal, args: [], lang: "js"}}}},
                ])
                .toArray();
            const seen = victimColl
                .aggregate([
                    {$project: {seen: {$function: {body: seesGlobal, args: [], lang: "js"}}}},
                    {$match: {seen: true}},
                ])
                .toArray();
            assert.eq(0, seen.length, "the victim's $function saw a global set by the attacker's", {
                i,
            });
        }
    });
});
