// Verify that speculativeAuthenticate in hello/isMaster is redacted from currentOp and the slow
// query log, and that speculative authentication still works.

load("jstests/libs/parallelTester.js");

(function() {
'use strict';

// Base64 of "\0user\0SECRET_SPECULATIVE_PAYLOAD_9f3a1c"; BinData is rendered as base64 in output.
const kSecret = "AHVzZXIAU0VDUkVUX1NQRUNVTEFUSVZFX1BBWUxPQURfOWYzYTFj";

const mongod = MongoRunner.runMongod({
    auth: "",
    keyFile: "jstests/libs/key1",
    setParameter: {logComponentVerbosity: tojson({command: 1})},
});
const admin = mongod.getDB("admin");
admin.createUser({user: "admin", pwd: "pwd", roles: ["root"]});
admin.auth("admin", "pwd");
admin.createUser({user: "monitor", pwd: "pwd", roles: ["clusterMonitor"]});
admin.createUser({
    user: "scram",
    pwd: "pwd",
    roles: ["readAnyDatabase"],
    mechanisms: ["SCRAM-SHA-256"],
});

const helloReply = assert.commandWorked(admin.runCommand({hello: 1}));

function speculativeAuth() {
    return {
        saslStart: 1,
        mechanism: "PLAIN",
        payload: BinData(0, kSecret),
        db: "$external",
    };
}

function runAwaitableHello(cmdName) {
    const thread = new Thread(
        function(host, cmdName, topologyVersionJson, specJson) {
            // BSON types do not survive being passed to a Thread, so rebuild them here.
            const res = new Mongo(host).getDB("admin").runCommand({
                [cmdName]: 1,
                topologyVersion: eval("(" + topologyVersionJson + ")"),
                maxAwaitTimeMS: 10 * 1000,
                speculativeAuthenticate: eval("(" + specJson + ")"),
            });
            assert.commandWorked(res);
        },
        mongod.host,
        cmdName,
        tojson(helloReply.topologyVersion),
        tojson(speculativeAuth()),
    );
    thread.start();
    return thread;
}

const monitor = new Mongo(mongod.host).getDB("admin");
assert(monitor.auth("monitor", "pwd"));

for (const cmdName of ["hello", "isMaster"]) {
    const thread = runAwaitableHello(cmdName);
    let entry;
    assert.soon(() => {
        const res = assert.commandWorked(monitor.runCommand({currentOp: 1, $all: true}));
        entry = res.inprog.find(
            (op) => op.command && op.command[cmdName] !== undefined &&
                op.command.speculativeAuthenticate !== undefined,
        );
        if (entry) {
            assert(!tojson(res).includes(kSecret), tojson(res));
        }
        return entry;
    }, "did not find in-flight " + cmdName);
    assert.eq(entry.command.speculativeAuthenticate, "xxx", tojson(entry));
    // Other identifying fields are preserved.
    assert.eq(entry.command[cmdName], 1, tojson(entry));
    assert(entry.hasOwnProperty("connectionId"), tojson(entry));
    thread.join();
}

// Slow query log path.
assert.commandWorked(admin.runCommand({profile: 0, slowms: 0}));
assert.commandWorked(admin.runCommand({hello: 1, speculativeAuthenticate: speculativeAuth()}));
const log = assert.commandWorked(admin.runCommand({getLog: "global"})).log;
assert(!log.some((l) => l.includes(kSecret)), "secret found in log");
assert(
    log.some((l) => l.includes('"hello"') && l.includes('"speculativeAuthenticate":"xxx"')),
    "redacted hello not found in log",
);

// The waitInHello fail point logs the hello command and must not bypass redaction.
assert.commandWorked(
    admin.runCommand({
        configureFailPoint: "waitInHello",
        mode: "alwaysOn",
        data: {delayMillis: 1},
    }),
);
assert.commandWorked(admin.runCommand({hello: 1, speculativeAuthenticate: speculativeAuth()}));
assert.commandWorked(admin.runCommand({configureFailPoint: "waitInHello", mode: "off"}));
const fpLog = assert.commandWorked(admin.runCommand({getLog: "global"})).log;
assert(
    fpLog.some((l) => l.includes("Fail point delays Hello processing")),
    "fail point not hit",
);
assert(!fpLog.some((l) => l.includes(kSecret)), "secret found in fail point log");

// Speculative authentication still works.
const before = admin.runCommand({serverStatus: 1})
                   .security.authentication.mechanisms["SCRAM-SHA-256"]
                   .speculativeAuthenticate.successful;
assert.eq(
    0,
    runMongoProgram(
        "mongo",
        "mongodb://scram:pwd@" + mongod.host + "/admin?authMechanism=SCRAM-SHA-256",
        "--eval",
        ";",
        ),
);
const after = admin.runCommand({serverStatus: 1})
                  .security.authentication.mechanisms["SCRAM-SHA-256"]
                  .speculativeAuthenticate.successful;
assert.eq(before + 1, after);

MongoRunner.stopMongod(mongod, null, {user: "admin", pwd: "pwd"});
})();
