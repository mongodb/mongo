/**
 * Tests that a connection claiming internalClient in hello cannot advance $configTime or
 * $topologyTime unless it is authenticated with ActionType::internal, and that authenticated
 * internal gossip still advances them.
 *
 * @tags: [
 *   config_shard_incompatible,
 * ]
 */

// The index consistency checker doesn't authenticate to the shard.
TestData.skipCheckingIndexesConsistentAcrossCluster = true;

const keyFile = "jstests/libs/key1";
const st = new ShardingTest({shards: 1, other: {keyFile: keyFile}});

const mongosAdmin = st.s.getDB("admin");
mongosAdmin.createUser({user: "admin", pwd: "pwd", roles: ["root"]});
assert(mongosAdmin.auth("admin", "pwd"));
assert.commandWorked(mongosAdmin.runCommand({enableSharding: "test"}));
assert.commandWorked(mongosAdmin.runCommand({shardCollection: "test.user", key: {x: 1}}));

// Users created through mongos live on the config server. Create a shard-local user to close the
// localhost exception on the shard.
const shardPrimary = st.rs0.getPrimary();
const configPrimary = st.configRS.getPrimary();
shardPrimary.getDB("admin").createUser({user: "admin", pwd: "pwd", roles: ["root"]});

function authedConn(node) {
    const conn = new Mongo(node.host);
    assert(conn.getDB("admin").auth("admin", "pwd"));
    return conn;
}

function lastSeenConfigTime(conn) {
    return assert.commandWorked(conn.adminCommand({serverStatus: 1}))
        .sharding.lastSeenConfigServerOpTime.ts;
}

function claimInternal(conn) {
    const wv = assert.commandWorked(conn.adminCommand({hello: 1})).maxWireVersion;
    assert.commandWorked(conn.adminCommand({
        hello: 1,
        internalClient: {minWireVersion: NumberInt(wv), maxWireVersion: NumberInt(wv)},
    }));
}

// Runs 'cmd' on a connection that claims internalClient and is authenticated as __system.
function runAsInternalSystem(node, cmd) {
    const conn = new Mongo(node.host);
    claimInternal(conn);
    const res = authutil.asCluster(conn, keyFile, () => conn.adminCommand(cmd));
    conn.close();
    return assert.commandWorked(res);
}

function topologyTime(node) {
    return runAsInternalSystem(node, {ping: 1}).$topologyTime;
}

// Well inside maxAcceptableLogicalClockDriftSecs, so the rate limiter is not what rejects it.
const forged = Timestamp(Math.floor(Date.now() / 1000) + 3600, 1);

for (const node of [shardPrimary, configPrimary]) {
    const adminConn = authedConn(node);
    adminConn.getDB("admin").createUser({user: "unprivileged", pwd: "pwd", roles: []});
    adminConn.close();

    for (const authenticated of [true, false]) {
        jsTestLog("Forging vector clock components against " + node.host +
                  (authenticated ? " as an unprivileged user" : " without authentication"));
        const conn = new Mongo(node.host);
        claimInternal(conn);
        if (authenticated) {
            assert(conn.getDB("admin").auth("unprivileged", "pwd"));
        }

        // Command that does not require auth.
        const pingRes = assert.commandWorked(
            conn.adminCommand({ping: 1, $configTime: forged, $topologyTime: forged}));
        assert(!pingRes.$configTime || timestampCmp(pingRes.$configTime, forged) < 0,
               tojson(pingRes));
        assert(!pingRes.$topologyTime || timestampCmp(pingRes.$topologyTime, forged) < 0,
               tojson(pingRes));

        // Authenticated clients read gossip before the command privilege check. Explicit
        // readConcern is required on internalClient connections for the command to reach it.
        assert.commandFailedWithCode(
            conn.getDB("test").runCommand({
                find: "user",
                filter: {},
                readConcern: {level: "local"},
                $configTime: forged,
                $topologyTime: forged
            }),
            ErrorCodes.Unauthorized);
        const afterFailure = runAsInternalSystem(node, {ping: 1});
        for (const component of ["$configTime", "$topologyTime"]) {
            assert.lt(timestampCmp(afterFailure[component], forged), 0, tojson(afterFailure));
        }
        conn.close();
    }
}

// Allow time for any forged value to propagate through signed internal traffic.
sleep(10 * 1000);

for (const [name, conn] of [["shard", authedConn(shardPrimary)],
                            ["config server", authedConn(configPrimary)],
                            ["mongos", st.s]]) {
    assert.lt(timestampCmp(lastSeenConfigTime(conn), forged),
              0,
              "ConfigTime advanced to forged value on " + name);
}
for (const node of [shardPrimary, configPrimary]) {
    assert.lt(timestampCmp(topologyTime(node), forged),
              0,
              "TopologyTime advanced to forged value on " + node.host);
}

// Routed operations keep working.
const testDB = st.s.getDB("test");
assert.commandWorked(testDB.user.insert({x: 1}));
assert.eq(1, testDB.user.find({x: 1}).itcount());

// Authenticated internal gossip still advances ConfigTime.
{
    const shardAdmin = authedConn(shardPrimary);
    const current = lastSeenConfigTime(shardAdmin);
    const next = Timestamp(current.getTime(), current.getInc() + 1);

    runAsInternalSystem(shardPrimary, {ping: 1, $configTime: next});

    assert.gte(timestampCmp(lastSeenConfigTime(shardAdmin), next), 0);
}

st.stop();
