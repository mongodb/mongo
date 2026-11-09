// This tests that the shell successfully breaks down the URI and authenticates using
// the specified auth mechanism.

(function() {
'use strict';

const runURIAuthTest = function(userMech, uriMech, authMechanism) {
    const conn = MongoRunner.runMongod({
        auth: "",
        slowms: 30000,  // Don't log slow operations to improve test reliability
    });
    const adminDB = conn.getDB("admin");

    adminDB.createUser({
        user: "u",
        pwd: "p",
        roles: ["root"],

    });
    adminDB.auth("u", "p");
    adminDB.setLogLevel(2, "command");

    if (userMech) {
        adminDB.createUser({
            user: "user",
            pwd: "password",
            roles: ["root"],
            mechanisms: [authMechanism],
        });
    } else {
        adminDB.createUser({
            user: "user",
            pwd: "password",
            roles: ["root"],
        });
    }

    var uri;

    if (uriMech) {
        uri = "mongodb://user:password@localhost:" + conn.port +
            "/admin?authMechanism=" + authMechanism;
    } else {
        uri = "mongodb://user:password@localhost:" + conn.port;
    }

    var shell = runMongoProgram('mongo', uri, "--eval", "db.getName()");
    assert.eq(shell, 0, "Should be able to connect with specified params.");

    const log = adminDB.runCommand({getLog: "global"});
    adminDB.logout();
    // The speculative saslStart inside hello is redacted from the log, so check the mechanism
    // reported by the "Successfully authenticated" log line instead.
    const authLines = log.log.map((line) => JSON.parse(line))
                          .filter((entry) => entry.id === 5286306 && entry.attr.user === "user");
    assert.gte(authLines.length, 1, "Expected a successful authentication for 'user'");
    authLines.forEach((entry) => assert.eq(entry.attr.mechanism, authMechanism, tojson(entry)));

    MongoRunner.stopMongod(conn);
};

const SCRAM_SHA_256 = "SCRAM-SHA-256";
const SCRAM_SHA_1 = "SCRAM-SHA-1";

jsTestLog("Test that a mechanism specified in the URI is the chosen authentication method.");
runURIAuthTest(false, true, SCRAM_SHA_256);

jsTestLog("Test that a mechanism specified in CreateUser() is the chosen authentication method.");
runURIAuthTest(true, false, SCRAM_SHA_1);

jsTestLog("Test that SCRAM-SHA-256 is the default authentication method.");
runURIAuthTest(false, false, SCRAM_SHA_256);
})();
