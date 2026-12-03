import {dropHistograms, findHistogramDoc} from "jstests/libs/query/histogram_stats_utils.js";

const conn = MongoRunner.runMongod();
assert.neq(null, conn, "mongod was unable to start up");

const db = conn.getDB(jsTestName());

const coll = db.cqf_test_analyze_sample;
coll.drop();
dropHistograms(db);

let data = [];
for (let i = 0; i < 10000; i++) {
    data.push({_id: i, x: i});
}

assert.commandWorked(coll.insertMany(data));

assert.commandWorked(db.runCommand({analyze: coll.getName(), statType: "histograms", key: "x"}));
const fullStats = findHistogramDoc(db, coll.getName(), "x");
const fullBounds = fullStats.statistics.scalarHistogram.bounds;

assert.commandWorked(
    db.runCommand({analyze: coll.getName(), statType: "histograms", key: "x", sampleRate: 0.01}),
);
const sampleStats = findHistogramDoc(db, coll.getName(), "x");
const sampleBounds = sampleStats.statistics.scalarHistogram.bounds;

// Use histogram bounds as a proxy to verify that sampling occured
assert.neq(fullBounds, sampleBounds);
assert.eq(0.01, sampleStats.statistics.sampleRate);
// Sampling draws a fixed number of documents (with replacement).
assert.eq(100, sampleStats.statistics.documents);

// Test sampleSize
assert.commandWorked(
    db.runCommand({analyze: coll.getName(), statType: "histograms", key: "x", sampleSize: 1000}),
);
const sampleSizeStats = findHistogramDoc(db, coll.getName(), "x");
assert.eq(0.1, sampleSizeStats.statistics.sampleRate);
assert.eq(1000, sampleSizeStats.statistics.documents);

assert.commandWorked(
    db.runCommand({
        analyze: coll.getName(),
        statType: "histograms",
        key: "x",
        sampleSize: 100000000,
    }),
);
const sampleSizeFullStats = findHistogramDoc(db, coll.getName(), "x");
assert.eq(1.0, sampleSizeFullStats.statistics.sampleRate);

// Rates round up so a small collection still gets a draw.
assert.commandWorked(coll.deleteMany({}));
assert.commandWorked(coll.insertMany([{_id: 0}, {_id: 1}, {_id: 2}]));
assert.commandWorked(
    db.runCommand({analyze: coll.getName(), statType: "histograms", key: "x", sampleRate: 0.01}),
);
assert.eq(1, findHistogramDoc(db, coll.getName(), "x").statistics.documents);

// Test sampling on empty collection
assert.commandWorked(coll.deleteMany({}));
assert.commandWorked(
    db.runCommand({analyze: coll.getName(), statType: "histograms", key: "x", sampleRate: 0.5}),
);
assert.commandWorked(
    db.runCommand({analyze: coll.getName(), statType: "histograms", key: "x", sampleSize: 1000}),
);

MongoRunner.stopMongod(conn);
