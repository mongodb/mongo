// Validate FTDC can gather collStats for collections

// Scenarios that are tested
// -------------------------
// Bad namespace on startup
// Valid collections
// Bad namespace at runtime
// Missing collection

import {getParameter, setParameter, verifyGetDiagnosticData} from "jstests/libs/ftdc.js";

// Validate we fail at startup on bad input.
const startupErr = assert.throws(() =>
    MongoRunner.runMongod({
        setParameter: "diagnosticDataCollectionStatsNamespaces=local",
    }),
);
assert.eq(startupErr.returnCode, MongoRunner.EXIT_BADOPTIONS);

let m = MongoRunner.runMongod({
    setParameter: "diagnosticDataCollectionStatsNamespaces=admin.system.version",
});
let adminDb = m.getDB("admin");

assert.eq(getParameter(adminDb, "diagnosticDataCollectionStatsNamespaces"), [
    "admin.system.version",
]);

// Validate that collection stats are collected
let doc;
assert.soon(() => {
    doc = verifyGetDiagnosticData(adminDb);
    return (
        doc.collectionStats.hasOwnProperty("admin.system.version") &&
        doc.collectionStats["admin.system.version"].ns == "admin.system.version"
    );
});

// Validate that incorrect changes have no effect
assert.commandFailed(setParameter(adminDb, {"diagnosticDataCollectionStatsNamespaces": ["local"]}));

assert.eq(getParameter(adminDb, "diagnosticDataCollectionStatsNamespaces"), [
    "admin.system.version",
]);

// Validate that collection stats are collected for runtime collections and that we do not crash
// for a non-existent collection
assert.commandWorked(m.getDB("test").createCollection("runtime_coll"));
assert.commandWorked(
    setParameter(adminDb, {
        "diagnosticDataCollectionStatsNamespaces": ["test.runtime_coll", "admin.does_not_exist"],
    }),
);
assert.soon(() => {
    let result = assert.commandWorked(adminDb.runCommand("getDiagnosticData"));
    jsTestLog("Collected: " + tojson(result));
    let collectionStats = result.data.collectionStats;
    return (
        collectionStats.hasOwnProperty("test.runtime_coll") &&
        collectionStats["test.runtime_coll"].ns == "test.runtime_coll"
    );
});

// Validate that when it is disabled, we stop collecting
assert.commandWorked(setParameter(adminDb, {"diagnosticDataCollectionStatsNamespaces": []}));

assert.eq(getParameter(adminDb, "diagnosticDataCollectionStatsNamespaces"), []);

assert.soon(() => {
    let result = assert.commandWorked(adminDb.runCommand("getDiagnosticData"));
    jsTestLog("Collected: " + tojson(result));
    return !result.data.hasOwnProperty("collectionStats");
});

MongoRunner.stopMongod(m);
