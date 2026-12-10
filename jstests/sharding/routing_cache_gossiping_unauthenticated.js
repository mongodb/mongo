/**
 * Tests that routing cache gossip is only disclosed to internal clients, i.e. to connections that
 * both identify themselves as one and are authorized to act as one.
 */
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

const keyFile = "jstests/libs/key1";
const nss = "test.foo";

describe("routing cache gossiping to non-internal clients", function () {
    let st;
    let conn;

    before(function () {
        // Without auth there is no distinction between internal and external clients.
        st = new ShardingTest({shards: 1, config: 1, keyFile});
        const adminDB = st.s.getDB("admin");
        assert.commandWorked(
            adminDB.runCommand({createUser: "admin", pwd: "pwd", roles: ["root"]}),
        );
        assert.eq(1, adminDB.auth("admin", "pwd"));

        // Warm the shard's routing cache so that it has a version to gossip.
        assert.commandWorked(st.s.adminCommand({shardCollection: nss, key: {_id: 1}}));
        assert.commandWorked(st.s.getDB("test").foo.insertOne({_id: 1}));
        assert.commandWorked(
            st.s.getDB("test").runCommand({aggregate: "foo", pipeline: [], cursor: {}}),
        );
    });

    after(function () {
        if (st) {
            st.stop();
        }
    });

    beforeEach(function () {
        conn = new Mongo(st.shard0.host);
    });

    afterEach(function () {
        conn.close();
    });

    // 'Mongo.prototype.getDB' would authenticate implicitly under --keyFile, so use a raw DB.
    function pingRequestingGossip() {
        return assert.commandWorked(
            new DB(conn, "admin").runCommand({ping: 1, requestGossipRoutingCache: [nss]}),
        );
    }

    function claimInternalClient() {
        const adminDB = new DB(conn, "admin");
        // The internal-client handshake requires maxWireVersion. Read it from the shard's hello
        // response to simulate a client that supports the same wire protocol version as the shard.
        const {maxWireVersion} = assert.commandWorked(adminDB.runCommand({hello: 1}));
        assert.commandWorked(
            adminDB.runCommand({
                hello: 1,
                internalClient: {maxWireVersion: NumberInt(maxWireVersion)},
            }),
        );
    }

    function assertNoGossip(reply) {
        assert(!reply.hasOwnProperty("routingCacheGossip"), "routing table leaked", {reply});
    }

    it("gossips to an authenticated internal client", function () {
        const reply = authutil.asCluster(conn, keyFile, () => {
            claimInternalClient();
            return pingRequestingGossip();
        });
        assert(reply.hasOwnProperty("routingCacheGossip"), "expected gossip", {reply});
    });

    it("does not gossip to an authenticated non-internal client", function () {
        assertNoGossip(authutil.asCluster(conn, keyFile, () => pingRequestingGossip()));
    });

    // Claiming to be an internal client is not enough; the claim is honoured only once authorized.
    it("does not gossip to an unauthenticated internal client claim", function () {
        claimInternalClient();
        assertNoGossip(pingRequestingGossip());
    });

    it("does not gossip to an unauthenticated client", function () {
        assertNoGossip(pingRequestingGossip());
    });
});
