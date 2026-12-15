// Test that the in memory sort capacity limit is checked for all "top N" sort candidates.
// SERVER-4716
// @tags: [
//   requires_getmore,
//   # Getting 'Incomplete history detected for transaction' when this test runs with txns.
//   does_not_support_retryable_writes,
//   # The number of documents needed to exceed the sort memory limit on some shard is derived
//   # from the number of shards in the cluster, which must not change during the test.
//   assumes_stable_shard_list,
// ]

// TODO SERVER-92452: This test fails in burn-in with the 'inMemory' engine with the 'WT_CACHE_FULL'
// error. This is a known issue and can be ignored. Remove this comment once SERVER-92452 is fixed.

import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";

const t = db[jsTestName()];
t.drop();

assert.commandWorked(t.createIndex({b: 1}));

let docs = Array.from({length: 100}, (_, i) => {
    return {a: i, b: i};
});
assert.commandWorked(t.insert(docs));

// Size the data by the total number of shards in the cluster to allow for rebalancing.
// Writing 120 large documents per shard guarantees (pigeonhole) that at least one shard still holds
// enough of them to exceed the in memory sort limit.
const numShards = FixtureHelpers.isSharded(t)
    ? db.getSiblingDB("config").shards.countDocuments({})
    : 1;
const numLargeDocumentsToWrite = 120 * numShards;

jsTestLog("numShards = " + numShards + "; numLargeDocumentsToWrite = " + numLargeDocumentsToWrite);

// These large documents will not be part of the initial set of "top 100" matches, and they will
// not be part of the final set of "top 100" matches returned to the client.  However, they are
// an intermediate set of "top 100" matches and should trigger an in memory sort capacity
// exception.
const big = new Array(1024 * 1024).toString();
docs = Array.from({length: numLargeDocumentsToWrite}, (_, i) => {
    const k = 100 + i;
    return {a: k, b: k, big: big};
});
assert.commandWorked(t.insert(docs));

docs = Array.from({length: 100}, (_, i) => {
    const k = 100 + numLargeDocumentsToWrite + i;
    return {a: k, b: k};
});
assert.commandWorked(t.insert(docs));

jsTestLog(
    "Collection " +
        t.getFullName() +
        " populated with " +
        t.countDocuments({}) +
        " documents. Checking allowDiskUse=false behavior.",
);

assert.throwsWithCode(
    () => t.find().sort({a: -1}).allowDiskUse(false).hint({b: 1}).limit(100).itcount(),
    ErrorCodes.QueryExceededMemoryLimitNoDiskUseAllowed,
);
assert.throwsWithCode(
    () =>
        t.find().sort({a: -1}).allowDiskUse(false).hint({b: 1}).showDiskLoc().limit(100).itcount(),
    ErrorCodes.QueryExceededMemoryLimitNoDiskUseAllowed,
);
