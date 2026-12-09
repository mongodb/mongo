/**
 * Tests that when auth is enabled, an unauthenticated client must not be allowed to send a
 * readConcern or writeConcern field on any request.
 *
 * @tags: [requires_auth]
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

// Curated subset of commands an unauthenticated client is allowed to run (requiresAuth() == false)
// Only "production", general-purpose commands belong here;
// `saslStart` is pre-auth too but is special-cased below (it fails with a SASL error).
//
// This list is kept in sync with the server by assertPreAuthCoverage(), which derives the full
// requiresAuth:false set from {listCommands: 1} (the server reports the flag per command) and
// fails loudly whenever a command is added or removed without the test being updated. Anything
// pre-auth that is intentionally NOT exercised here is listed in `preAuthExcluded` with a reason.
const preAuthCommands = ["hello", "ping", "listCommands", "buildInfo", "connectionStatus"];

// Pre-auth commands intentionally not exercised.
const preAuthExcluded = {
    // Auth conversation: bare calls fail with a SASL/protocol error rather than ok:1.
    saslStart: "bare call fails with SASL error; exercised separately below",
    saslContinue: "requires an in-progress saslStart session",
    authenticate: "legacy auth command; wraps saslStart, same special handling",

    // Legacy handshake aliases of `hello` (covered via `hello`).
    isMaster: "legacy alias of hello; covered via hello",
    ismaster: "lower-case legacy alias of hello",

    // Internal / test-only commands not meaningful to exercise here.
    _isSelf: "internal server-to-server command",
    echo: "testOnly",
    configureFailPoint: "testOnly; requires a failpoint name + mode",
    waitForFailPoint: "testOnly; requires a failpoint name",
    refreshLogicalSessionCacheNow: "testOnly",
    testDeprecation: "testOnly",
    pinHistoryReplicated: "testOnly",
    persistenceProviderProperties: "testOnly",

    // Enterprise stream commands (feature-flag gated; pre-auth only when built with the
    // enterprise module). Not relevant to concern rejection.
    streams_startStreamProcessor: "enterprise streams; feature-flag gated",
    streams_stopStreamProcessor: "enterprise streams; feature-flag gated",
    streams_listStreamProcessors: "enterprise streams; feature-flag gated",
    streams_writeCheckpoint: "enterprise streams; feature-flag gated",
    streams_startStreamSample: "enterprise streams; feature-flag gated",
    streams_getMoreStreamSample: "enterprise streams; feature-flag gated",
    streams_getStats: "enterprise streams; feature-flag gated",
    streams_testOnlyInsert: "enterprise streams; feature-flag gated",
    streams_getMetrics: "enterprise streams; feature-flag gated",
    streams_sendEvent: "enterprise streams; feature-flag gated",
    streams_updateFeatureFlags: "enterprise streams; feature-flag gated",
    streams_updateConnection: "enterprise streams; feature-flag gated",
    streams_testOnlyGetFeatureFlags: "enterprise streams; feature-flag gated",
    streams_previewStream: "enterprise streams; feature-flag gated",
    streams_getMorePreview: "enterprise streams; feature-flag gated",
    streams_stopPreview: "enterprise streams; feature-flag gated",
};

// Cross-check the curated lists above against the server's own requiresAuth reporting. Called
// once per topology from runUnauthRejectionTest so a drift in either direction is caught.
function assertPreAuthCoverage(admin) {
    const res = assert.commandWorked(admin.runCommand({listCommands: 1}));
    const observed = Object.keys(res.commands).filter(
        (name) => res.commands[name].requiresAuth === false,
    );
    const observedSet = new Set(observed);
    const classified = new Set([...preAuthCommands, ...Object.keys(preAuthExcluded)]);

    // Direction 1: a command we exercise must actually be pre-auth (catches a command losing
    // pre-auth status or being renamed/removed).
    const noLongerPreAuth = preAuthCommands.filter((c) => !observedSet.has(c));
    assert(
        noLongerPreAuth.length === 0,
        "preAuthCommands lists commands that are no longer requiresAuth:false: " +
            tojson(noLongerPreAuth) +
            ". Update preAuthCommands or restore requiresAuth()==false.",
        {observed},
    );

    // Direction 2: any pre-auth command the server reports must be classified here (catches a
    // new pre-auth command being added without test coverage).
    const unclassified = observed.filter((c) => !classified.has(c));
    assert(
        unclassified.length === 0,
        "New pre-auth (requiresAuth:false) commands not classified in this test: " +
            tojson(unclassified) +
            ". Add each to preAuthCommands (and it will be exercised) or to preAuthExcluded " +
            "with a reason.",
        {observed},
    );
}

// A simple saslStart command with a dummy payload. On its own it fails with a SASL/protocol error, and adding a concern must flip the error to Unauthorized, proving our check fires
// before SASL processing.
const saslBase = {saslStart: 1, mechanism: "SCRAM-SHA-1", payload: new BinData(0, "")};

function codeOf(res) {
    return res.ok ? undefined : res.code;
}

function assertRejectedUnauthorized(db, cmdObj, label) {
    assert.commandFailedWithCode(
        db.runCommand(cmdObj),
        ErrorCodes.Unauthorized,
        `${label}: expected Unauthorized`,
    );
}

function assertWorks(db, cmdObj, label) {
    assert.commandWorked(db.runCommand(cmdObj), `${label}: command unexpectedly failed`);
}

function runUnauthRejectionTest(admin) {
    // Verify that the curated pre-auth lists above match the server before exercising them, so this
    // test fails loudly if a pre-auth command is added or removed without an update here.
    assertPreAuthCoverage(admin);

    for (const cmd of preAuthCommands) {
        // Baseline: the pre-auth command itself still works without any concern field.
        assertWorks(admin, {[cmd]: 1}, `unauth baseline ${cmd}`);

        // readConcern present (with a level) -> Unauthorized.
        assertRejectedUnauthorized(
            admin,
            {[cmd]: 1, readConcern: {level: "local"}},
            `unauth ${cmd}+readConcern{level}`,
        );

        // readConcern present as an empty object -> Unauthorized (the whole field is rejected).
        assertRejectedUnauthorized(
            admin,
            {[cmd]: 1, readConcern: {}},
            `unauth ${cmd}+readConcern{}`,
        );

        // readConcern present as null -> Unauthorized. The check rejects on field presence
        // (pre-parse), so a null value is rejected even though IDL would parse it as absent.
        assertRejectedUnauthorized(
            admin,
            {[cmd]: 1, readConcern: null},
            `unauth ${cmd}+readConcern{null}`,
        );

        // writeConcern present -> Unauthorized.
        assertRejectedUnauthorized(
            admin,
            {[cmd]: 1, writeConcern: {w: 1}},
            `unauth ${cmd}+writeConcern{w:1}`,
        );

        // writeConcern present as an empty object -> Unauthorized.
        assertRejectedUnauthorized(
            admin,
            {[cmd]: 1, writeConcern: {}},
            `unauth ${cmd}+writeConcern{}`,
        );

        // Note: writeConcern: null is not asserted here because the mongo shell extracts the
        // writeConcern field as an object client-side and rejects a null value before the
        // request is sent. The server-side check rejects on field presence (hasField), so a
        // raw client sending writeConcern: null would be rejected with Unauthorized, but that
        // path cannot be exercised through runCommand.
    }

    // saslStart is pre-auth too. A bare saslStart fails with a SASL/protocol error (NOT
    // Unauthorized) because the payload is a dummy; adding a readConcern must flip the error to
    // Unauthorized, proving our check fires before SASL processing.
    const saslBaseRes = admin.runCommand(saslBase);
    assert.commandFailed(saslBaseRes, "bare saslStart should fail (dummy payload)");
    assert.neq(
        codeOf(saslBaseRes),
        ErrorCodes.Unauthorized,
        "bare saslStart must not be rejected as Unauthorized",
    );
    assertRejectedUnauthorized(
        admin,
        {...saslBase, readConcern: {level: "local"}},
        "unauth saslStart+readConcern",
    );
    assertRejectedUnauthorized(
        admin,
        {...saslBase, writeConcern: {w: 1}},
        "unauth saslStart+writeConcern",
    );
}

function runAuthedAcceptanceTest(admin) {
    for (const cmd of preAuthCommands) {
        // Baseline still works.
        assertWorks(admin, {[cmd]: 1}, `authed baseline ${cmd}`);

        // Explicit readConcern level "local" is supported everywhere -> succeeds when authenticated.
        assertWorks(
            admin,
            {[cmd]: 1, readConcern: {level: "local"}},
            `authed ${cmd}+readConcern{level}`,
        );

        // Assert that the command does not fail with Unauthorized when adding a readConcern or writeConcern.
        assertNotUnauthorized(admin, {[cmd]: 1, readConcern: {}}, `authed ${cmd}+readConcern{}`);
        assertNotUnauthorized(
            admin,
            {[cmd]: 1, writeConcern: {w: 1}},
            `authed ${cmd}+writeConcern{w:1}`,
        );
        assertNotUnauthorized(admin, {[cmd]: 1, writeConcern: {}}, `authed ${cmd}+writeConcern{}`);
    }
}

function assertNotUnauthorized(db, cmdObj, label) {
    const res = db.runCommand(cmdObj);
    assert.neq(
        codeOf(res),
        ErrorCodes.Unauthorized,
        `${label}: expected NOT Unauthorized, but got Unauthorized: ${tojson(res)}`,
    );
}

function readCounters(admin) {
    const ss = assert.commandWorked(admin.runCommand({serverStatus: 1}));
    return {
        rc: ss?.readConcernCounters?.unauthRejected,
        wc: ss?.opWriteConcernCounters?.unauthRejected,
    };
}

describe("pre-auth concern rejection (standalone mongod)", function () {
    let conn;
    let admin;
    const adminCreds = {user: "admin", pwd: "pwd"};

    before(function () {
        conn = MongoRunner.runMongod({
            auth: "",
            setParameter: {
                buildInfoAuthMode: "allowedPreAuth", // allow buildInfo to be pre-auth
                reportOpWriteConcernCountersInServerStatus: true, // expose opWriteConcernCounters in serverStatus
            },
        });
        admin = conn.getDB("admin");
        admin.createUser({...adminCreds, roles: jsTest.adminUserRoles});
    });

    after(function () {
        if (conn) {
            MongoRunner.stopMongod(conn, null, adminCreds);
        }
    });

    it("rejects readConcern/writeConcern from an unauthenticated client", function () {
        // Get the read and write concern counters from a separate authenticated connection (serverStatus requires auth).
        const counterConn = new Mongo(conn.host);
        const counterAdmin = counterConn.getDB("admin");
        assert(counterAdmin.auth(adminCreds.user, adminCreds.pwd), "counter-conn auth failed");
        const baseline = readCounters(counterAdmin);

        runUnauthRejectionTest(admin);

        const after = readCounters(counterAdmin);
        assert.gte(
            after.rc,
            baseline.rc + 1,
            "readConcernCounters.unauthRejected should have incremented",
            {after, baseline},
        );
        assert.gte(
            after.wc,
            baseline.wc + 1,
            "opWriteConcernCounters.unauthRejected should have incremented",
            {after, baseline},
        );
        counterConn.close();
    });

    it("allows readConcern/writeConcern from an authenticated client", function () {
        const authed = new Mongo(conn.host);
        const authedAdmin = authed.getDB("admin");
        assert(authedAdmin.auth(adminCreds.user, adminCreds.pwd), "admin auth failed");

        const before = readCounters(authedAdmin);
        runAuthedAcceptanceTest(authedAdmin);
        const after = readCounters(authedAdmin);
        assert.eq(
            after.rc,
            before.rc,
            "readConcernCounters.unauthRejected must not increment for authenticated traffic",
            {before, after},
        );
        assert.eq(
            after.wc,
            before.wc,
            "opWriteConcernCounters.unauthRejected must not increment for authenticated traffic",
            {before, after},
        );
        authed.close();
    });
});

describe("pre-auth concern rejection (mongos)", function () {
    let st;
    const adminCreds = {user: "admin", pwd: "pwd"};

    before(function () {
        st = new ShardingTest({
            name: jsTestName(),
            shards: 1,
            mongos: 1,
            config: 1,
            keyFile: "jstests/libs/key1",
            mongosOptions: {
                setParameter: {
                    buildInfoAuthMode: "allowedPreAuth", // allow buildInfo to be pre-auth
                    reportOpWriteConcernCountersInServerStatus: true, // expose opWriteConcernCounters in serverStatus
                },
            },
        });
        const admin = st.s.getDB("admin");
        admin.createUser({...adminCreds, roles: jsTest.adminUserRoles});
    });

    after(function () {
        if (st) {
            st.stop();
        }
    });

    it("rejects readConcern/writeConcern from an unauthenticated mongos client", function () {
        const unauth = new Mongo(st.s.host);
        const unauthAdmin = unauth.getDB("admin");

        // Get the read counters from a separate authenticated connection (serverStatus requires auth).
        //
        // The opWriteConcernCounters section is not exposed in serverStatus on mongos (it is
        // registered forShard-only), so only readConcernCounters.unauthRejected is asserted here.
        // The writeConcern rejection itself is exercised by runUnauthRejectionTest and is expected
        // to return Unauthorized, the same as on mongod / replica set.
        const counterConn = new Mongo(st.s.host);
        const counterAdmin = counterConn.getDB("admin");
        assert(
            counterAdmin.auth(adminCreds.user, adminCreds.pwd),
            "mongos counter-conn auth failed",
        );
        const ssBefore = assert.commandWorked(counterAdmin.runCommand({serverStatus: 1}));
        const rcBefore = ssBefore?.readConcernCounters?.unauthRejected;

        runUnauthRejectionTest(unauthAdmin);

        const ssAfter = assert.commandWorked(counterAdmin.runCommand({serverStatus: 1}));
        const rcAfter = ssAfter?.readConcernCounters?.unauthRejected;
        assert.gte(
            rcAfter,
            rcBefore + 1,
            "mongos readConcernCounters.unauthRejected should have incremented",
            {rcBefore, rcAfter},
        );

        unauth.close();
        counterConn.close();
    });

    it("allows readConcern/writeConcern from an authenticated mongos client", function () {
        const authed = new Mongo(st.s.host);
        const authedAdmin = authed.getDB("admin");
        assert(authedAdmin.auth(adminCreds.user, adminCreds.pwd), "mongos admin auth failed");

        const ssBefore = assert.commandWorked(authedAdmin.runCommand({serverStatus: 1}));
        const rcBefore = ssBefore?.readConcernCounters?.unauthRejected;
        runAuthedAcceptanceTest(authedAdmin);
        const ssAfter = assert.commandWorked(authedAdmin.runCommand({serverStatus: 1}));
        const rcAfter = ssAfter?.readConcernCounters?.unauthRejected;
        assert.eq(
            rcAfter,
            rcBefore,
            "mongos readConcernCounters.unauthRejected must not increment for authenticated traffic",
            {rcBefore, rcAfter},
        );
        authed.close();
    });
});

describe("pre-auth concern rejection (replica set)", function () {
    let rst;
    let primary;
    const adminCreds = {user: "admin", pwd: "pwd"};

    before(function () {
        rst = new ReplSetTest({
            name: jsTestName(),
            nodes: 1,
            nodeOptions: {
                setParameter: {
                    buildInfoAuthMode: "allowedPreAuth", // allow buildInfo to be pre-auth
                    reportOpWriteConcernCountersInServerStatus: true, // expose opWriteConcernCounters
                },
            },
        });
        rst.startSet({keyFile: "jstests/libs/key1"});
        rst.initiate();
        primary = rst.getPrimary();
        const admin = primary.getDB("admin");
        admin.createUser({...adminCreds, roles: jsTest.adminUserRoles});
    });

    after(function () {
        if (rst) {
            rst.stopSet();
        }
    });

    it("rejects readConcern/writeConcern from an unauthenticated replica set client", function () {
        // Read counters from a separate authenticated connection (serverStatus requires auth).
        const counterConn = new Mongo(primary.host);
        const counterAdmin = counterConn.getDB("admin");
        assert(counterAdmin.auth(adminCreds.user, adminCreds.pwd), "rs counter-conn auth failed");
        const baseline = readCounters(counterAdmin);

        const unauth = new Mongo(primary.host);
        const unauthAdmin = unauth.getDB("admin");
        runUnauthRejectionTest(unauthAdmin);

        const after = readCounters(counterAdmin);
        assert.gte(
            after.rc,
            baseline.rc + 1,
            "rs readConcernCounters.unauthRejected should have incremented",
            {after, baseline},
        );
        assert.gte(
            after.wc,
            baseline.wc + 1,
            "rs opWriteConcernCounters.unauthRejected should have incremented",
            {after, baseline},
        );

        unauth.close();
        counterConn.close();
    });

    it("allows readConcern/writeConcern from an authenticated replica set client", function () {
        const authed = new Mongo(primary.host);
        const authedAdmin = authed.getDB("admin");
        assert(authedAdmin.auth(adminCreds.user, adminCreds.pwd), "rs admin auth failed");

        const before = readCounters(authedAdmin);
        runAuthedAcceptanceTest(authedAdmin);
        const after = readCounters(authedAdmin);
        assert.eq(
            after.rc,
            before.rc,
            "rs readConcernCounters.unauthRejected must not increment for authenticated traffic",
            {before, after},
        );
        assert.eq(
            after.wc,
            before.wc,
            "rs opWriteConcernCounters.unauthRejected must not increment for authenticated traffic",
            {before, after},
        );
        authed.close();
    });
});
