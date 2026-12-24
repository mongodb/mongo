/**
 * Tests that the wiredTigerEvictionThreadsMin and wiredTigerEvictionThreadsMax configs can be
 * set at startup and runtime.
 * Tests changing wiredTigerEvictionThreadsMin and wiredTigerEvictionThreadsMax at runtime using
 * wiredTigerEvictionThreadsFixed parameter.
 *
 * @tags: [
 *   requires_persistence,
 *   requires_wiredtiger,
 * ]
 */
function assertEvictionThreadValue(threadConfig, value) {
    const runtimeConfig = db.adminCommand({
        getParameter: 1,
        [threadConfig]: 1,
    });
    assert.eq(
        runtimeConfig[threadConfig],
        value,
        `Expected ${threadConfig} to be set by the wiredTigerEvictionThreadsFixed`,
    );
}

const startupValue = 5;
const conn = MongoRunner.runMongod({
    setParameter: {
        wiredTigerEvictionThreadsMin: startupValue,
        wiredTigerEvictionThreadsMax: startupValue,
    },
});

const db = conn.getDB("test");
const admin = conn.getDB("admin");
admin.setLogLevel(1);

const runtimeValue = 3;

jsTestLog("minThreads: ", runtimeValue);
assert.commandWorked(
    db.adminCommand({setParameter: 1, wiredTigerEvictionThreadsMin: runtimeValue}),
);

jsTestLog("maxThreads: ", runtimeValue);
assert.commandWorked(
    db.adminCommand({setParameter: 1, wiredTigerEvictionThreadsMax: runtimeValue}),
);

// check startup value was set and is being replaced by the new runtime value
checkLog.contains(db, `"newValue":"${runtimeValue}.0","oldValue":"${startupValue}"`);
checkLog.containsJson(conn, 10724800); // Log ID: call to _conn->reconfigure

const fixedThreadsParameterDefinition = db.adminCommand({
    getParameter: {showDetails: true},
    wiredTigerEvictionThreadsFixed: 1,
});

jsTestLog("Validate wiredTigerEvictionThreadsFixed definition");
assert.eq(
    false,
    fixedThreadsParameterDefinition.wiredTigerEvictionThreadsFixed.settableAtStartup,
    "wiredTigerEvictionThreadsFixed settable at startup",
);
assert.eq(
    true,
    fixedThreadsParameterDefinition.wiredTigerEvictionThreadsFixed.settableAtRuntime,
    "wiredTigerEvictionThreadsFixed settable at runtime",
);
assert.eq(
    "###",
    fixedThreadsParameterDefinition.wiredTigerEvictionThreadsFixed.value,
    "wiredTigerEvictionThreadsFixed value is redacted",
);

jsTestLog("fixedThreads sets minThreads and maxThreads");
const fixedValue = 10;
assert.commandWorked(
    db.adminCommand({setParameter: 1, wiredTigerEvictionThreadsFixed: fixedValue}),
);
assertEvictionThreadValue("wiredTigerEvictionThreadsMin", fixedValue);
assertEvictionThreadValue("wiredTigerEvictionThreadsMax", fixedValue);
checkLog.containsJson(conn, 10724800, {
    params: `eviction=(threads_min=${fixedValue},threads_max=${fixedValue})`,
});

jsTestLog("fixedThreads, minThreads and maxThreads bounds tests");
const minValue = 1;
assert.commandWorked(
    db.adminCommand({setParameter: 1, wiredTigerEvictionThreadsFixed: minValue}),
    "fixedThreads minimum allowed value must be aligned with minThreads and maxThreads parameters",
);
assert.commandWorked(
    db.adminCommand({setParameter: 1, wiredTigerEvictionThreadsMin: minValue}),
    "minThreads minimum allowed value must be aligned with fixedThreads parameter",
);
assert.commandWorked(
    db.adminCommand({setParameter: 1, wiredTigerEvictionThreadsMax: minValue}),
    "maxThreads minimum allowed value must be aligned with fixedThreads parameter",
);

const maxValue = 64;
assert.commandWorked(
    db.adminCommand({setParameter: 1, wiredTigerEvictionThreadsFixed: maxValue}),
    "fixedThreads maximum allowed value must be aligned with minThreads and maxThreads parameters",
);
assert.commandWorked(
    db.adminCommand({setParameter: 1, wiredTigerEvictionThreadsMax: maxValue}),
    "maxThreads maximum allowed value must be aligned with fixedThreads parameter",
);
assert.commandWorked(
    db.adminCommand({setParameter: 1, wiredTigerEvictionThreadsMin: maxValue}),
    "minThreads maximum allowed value must be aligned with fixedThreads parameter",
);

jsTestLog("Setting eviction threads to out of bounds value fails");
const outOfBoundsValue = maxValue + 1;
assert.commandFailed(
    db.adminCommand({setParameter: 1, wiredTigerEvictionThreadsFixed: outOfBoundsValue}),
    "fixedThreads out of bounds value must be aligned with minThreads and maxThreads parameters",
);
assert.commandFailed(
    db.adminCommand({setParameter: 1, wiredTigerEvictionThreadsMax: outOfBoundsValue}),
    "maxThreads out of bounds value must be aligned with fixedThreads parameter",
);
assert.commandFailed(
    db.adminCommand({setParameter: 1, wiredTigerEvictionThreadsMin: outOfBoundsValue}),
    "minThreads out of bounds value must be aligned with fixedThreads parameter",
);

MongoRunner.stopMongod(conn);
