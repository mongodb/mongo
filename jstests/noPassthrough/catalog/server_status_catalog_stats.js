/**
 * Tests that serverStatus contains a catalogStats section.
 * @tags: [
 *   requires_persistence,
 *   requires_replication,
 * ]
 */
import {areViewlessTimeseriesEnabled} from "jstests/core/timeseries/libs/viewless_timeseries_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {PersistenceProviderUtil} from "jstests/libs/server-rss/persistence_provider_util.js";

const replSet = new ReplSetTest({nodes: 2});
replSet.startSet();
replSet.initiate();

let primary = replSet.getPrimary();
let db1 = primary.getDB("db1");
let db2 = primary.getDB("db2");

// Disaggregated storage does not support local collections (including system.profile / profiling level > 0).
const supportsProfiling = PersistenceProviderUtil.allNodesHavePropertyWithValue(
    primary,
    "supportsLocalCollections",
    true,
);
const expectedSystemProfileCount = supportsProfiling ? 1 : 0;

const assertCatalogStats = (db, assertFn) => {
    assertFn(db.serverStatus().catalogStats);
};

let internalCollectionsAtStart;
let internalViewsAtStart;
assertCatalogStats(db1, (stats) => {
    assert.eq(0, stats.capped);
    assert.eq(0, stats.clustered);
    assert.eq(0, stats.collections);
    assert.eq(0, stats.systemProfile);
    assert.eq(0, stats.timeseries);
    assert.eq(0, stats.views);
    internalCollectionsAtStart = stats.internalCollections;
    internalViewsAtStart = stats.internalViews;
});

assert.commandWorked(db1.coll.insert({a: 1}));
assert.commandWorked(db1.createCollection("capped", {capped: true, size: 1024}));
assert.commandWorked(
    db1.createCollection("clustered", {clusteredIndex: {unique: true, key: {_id: 1}}}),
);
assert.commandWorked(db1.createCollection("view", {viewOn: "coll", pipeline: []}));
assert.commandWorked(db1.createCollection("ts", {timeseries: {timeField: "t"}}));

// A system.views collection should have been created.
let internalCollectionsCreated = 1;

if (!areViewlessTimeseriesEnabled(db1)) {
    // A system.buckets collection should have been created.
    internalCollectionsCreated += 1;
}

if (supportsProfiling) {
    // Create the profile collection.
    assert.commandWorked(db1.setProfilingLevel(2, 0));
    assert.eq(1, db1.coll.find({}).itcount());
    internalCollectionsCreated += 1;

    // Turn off profiler to avoid creating extra collections.
    assert.commandWorked(db1.setProfilingLevel(0, 100));
}

assertCatalogStats(db1, (stats) => {
    assert.eq(1, stats.capped);
    assert.eq(1, stats.clustered);
    assert.eq(3, stats.collections);
    assert.eq(expectedSystemProfileCount, stats.systemProfile);
    assert.eq(1, stats.timeseries);
    assert.eq(1, stats.views);
    assert.eq(internalCollectionsAtStart + internalCollectionsCreated, stats.internalCollections);
    assert.eq(internalViewsAtStart, stats.internalViews);
});

// Ensure the stats stay accurate in the view catalog with a collMod.
assert.commandWorked(db1.runCommand({collMod: "view", pipeline: [{$match: {a: 1}}]}));
assertCatalogStats(db1, (stats) => {
    assert.eq(1, stats.capped);
    assert.eq(1, stats.clustered);
    assert.eq(3, stats.collections);
    assert.eq(expectedSystemProfileCount, stats.systemProfile);
    assert.eq(1, stats.timeseries);
    assert.eq(1, stats.views);
    assert.eq(internalCollectionsAtStart + internalCollectionsCreated, stats.internalCollections);
    assert.eq(internalViewsAtStart, stats.internalViews);
});

assert.commandWorked(db2.coll.insert({a: 1}));
assert.commandWorked(db2.createCollection("capped", {capped: true, size: 1024}));
assert.commandWorked(
    db2.createCollection("clustered", {clusteredIndex: {unique: true, key: {_id: 1}}}),
);
assert.commandWorked(db2.createCollection("view", {viewOn: "coll", pipeline: []}));
assert.commandWorked(db2.createCollection("ts", {timeseries: {timeField: "t"}}));

// A system.views collection should have been created.
internalCollectionsCreated += 1;

if (!areViewlessTimeseriesEnabled(db2)) {
    // A system.buckets collection should have been created.
    internalCollectionsCreated += 1;
}

assertCatalogStats(db1, (stats) => {
    assert.eq(2, stats.capped);
    assert.eq(2, stats.clustered);
    assert.eq(6, stats.collections);
    assert.eq(expectedSystemProfileCount, stats.systemProfile);
    assert.eq(2, stats.timeseries);
    assert.eq(2, stats.views);
    assert.eq(internalCollectionsAtStart + internalCollectionsCreated, stats.internalCollections);
    assert.eq(internalViewsAtStart, stats.internalViews);
});

replSet.stopSet(undefined, /* restart */ true);
replSet.startSet({}, /* restart */ true);
primary = replSet.getPrimary();
db1 = primary.getDB("db1");
db2 = primary.getDB("db2");

// Ensure stats are the same after restart.
assertCatalogStats(db1, (stats) => {
    assert.eq(2, stats.capped);
    assert.eq(2, stats.clustered);
    assert.eq(6, stats.collections);
    assert.eq(expectedSystemProfileCount, stats.systemProfile);
    assert.eq(2, stats.timeseries);
    assert.eq(2, stats.views);
    assert.eq(internalCollectionsAtStart + internalCollectionsCreated, stats.internalCollections);
    assert.eq(internalViewsAtStart, stats.internalViews);
});

assert(db1.coll.drop());
assert(db1.capped.drop());
assert(db1.clustered.drop());
assert(db1.view.drop()); // (Note this doesn't drop the internal system.views collection)
assert(db1.ts.drop());

if (!areViewlessTimeseriesEnabled(db1)) {
    // The system.buckets collection will be dropped.
    internalCollectionsCreated -= 1;
}

assertCatalogStats(db1, (stats) => {
    assert.eq(1, stats.capped);
    assert.eq(1, stats.clustered);
    assert.eq(3, stats.collections);
    assert.eq(expectedSystemProfileCount, stats.systemProfile);
    assert.eq(1, stats.timeseries);
    assert.eq(1, stats.views);
    assert.eq(internalCollectionsAtStart + internalCollectionsCreated, stats.internalCollections);
    assert.eq(internalViewsAtStart, stats.internalViews);
});

db1.dropDatabase();

// The system.views (and system.profile if created) collections should be dropped.
internalCollectionsCreated -= 1 + expectedSystemProfileCount;

assertCatalogStats(db1, (stats) => {
    assert.eq(1, stats.capped);
    assert.eq(3, stats.collections);
    // The system.profile collection should be dropped.
    assert.eq(0, stats.systemProfile);
    assert.eq(1, stats.timeseries);
    assert.eq(1, stats.views);
    assert.eq(internalCollectionsAtStart + internalCollectionsCreated, stats.internalCollections);
    assert.eq(internalViewsAtStart, stats.internalViews);
});

db2.dropDatabase();

// The system.views collection should be dropped.
internalCollectionsCreated -= 1;

if (!areViewlessTimeseriesEnabled(db1)) {
    // The system.buckets collection should be dropped.
    internalCollectionsCreated -= 1;
}

assertCatalogStats(db1, (stats) => {
    assert.eq(0, stats.capped);
    assert.eq(0, stats.clustered);
    assert.eq(0, stats.collections);
    assert.eq(0, stats.systemProfile);
    assert.eq(0, stats.timeseries);
    assert.eq(0, stats.views);
    assert.eq(internalCollectionsAtStart + internalCollectionsCreated, stats.internalCollections);
    assert.eq(internalViewsAtStart, stats.internalViews);
});

replSet.stopSet();
