/**
 * Validate that backtraces are logged to a separate file
 *
 * @tags: [requires_persistence]
 */

// Because this test intentionally crashes the server via an fassert, we need to instruct the
// shell to clean up the core dump that is left behind.
TestData.cleanUpCoreDumpsFromExpectedCrash = true;

function parseLogFile(file) {
    const result = cat(file);
    const json_str = result.split("\n")[0];
    try {
        return JSON.parse(json_str);
    } catch (e) {
        jsTestLog("Failed to parse: " + result + "\n" + json_str);
        throw e;
    }
}

// Run MongoD successfully so we populate the data directory
let m = MongoRunner.runMongod({});

assert.commandWorked(m.getDB("test").foo.insert({x: 1}));

MongoRunner.stopMongod(m);

const dbpath = m.dbpath.replace("\\", "/");
const backtraceLogFile = `backtrace.log`;
const backtraceLogFileFullPath = dbpath + "/" + backtraceLogFile;

print(dbpath);

// Corrupt the WiredTiger. turtle file to trigger a backtrace
const command = `echo xxxxxxxxxxxxxxxxxxxxx > ${dbpath}/WiredTiger.turtle`;

let ret;
if (_isWindows()) {
    ret = runProgram("cmd.exe", "/c", command);
} else {
    ret = runProgram("/bin/sh", "-c", command);
}

assert.eq(ret, 0);

// Restart MongoD with the corrupted turtle file
m = MongoRunner.runMongod({
    setParameter: "backtraceLogFile=" + backtraceLogFileFullPath,
    dbpath: dbpath,
    restart: true,
    cleanData: false,
    waitForConnect: false,
});

// The OS may still be writing a core dump after the backtrace has been logged.
assert.eq(MongoRunner.EXIT_ABORT, waitProgram(m.pid));

// Check we have one log line
let log = parseLogFile(backtraceLogFileFullPath);
assert.eq(log["id"], 31380);
assert.eq(log["msg"], "BACKTRACE");
