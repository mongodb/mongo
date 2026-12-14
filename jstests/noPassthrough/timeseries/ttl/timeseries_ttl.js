/**
 * Tests the behavior of TTL _id on time-series collections. Ensures that data is only expired when
 * it is guaranteed to be past the maximum time range of a bucket.
 *
 * @tags: [
 *   assumes_no_implicit_collection_creation_after_drop,
 *   does_not_support_stepdowns,
 *   requires_getmore,
 * ]
 */
import {getTimeseriesCollForRawOps} from "jstests/libs/raw_operation_utils.js";
import {TTLUtil} from "jstests/libs/ttl/ttl_util.js";

// Run TTL monitor constantly to speed up this test.
const conn = MongoRunner.runMongod({setParameter: "ttlMonitorSleepSecs=1"});

const dbName = jsTestName();
const testDB = conn.getDB(dbName);

const timeFieldName = "time";
const metaFieldName = "host";
const expireAfterSeconds = 5;
// Explicit fixed bucketing: bucket boundaries are aligned to bucketMaxSpanSeconds intervals. Set
// explicitly so the test doesn't depend on the default bucketing behavior.
const bucketMaxSpanSeconds = 3600;

// With fixed bucketing a bucket's _id is aligned down to a bucketMaxSpanSeconds boundary, and the
// TTL monitor deletes buckets whose _id is older than now - expireAfterSeconds -
// bucketMaxSpanSeconds. A measurement exactly bucketMaxSpanSeconds old can sit just after a
// boundary, leaving its bucket _id within expireAfterSeconds of that cutoff and so not yet
// expired. Make "older than the bucket span" measurements old enough that their bucket is always
// expired, regardless of when the test runs.
const olderThanSpanMs = 1000 * (bucketMaxSpanSeconds + 2 * expireAfterSeconds);

// Bucket boundaries are aligned to bucketMaxSpanSeconds-second intervals. Compute minTime so that
// it falls in the same aligned bucket as maxTime, while staying as far back as 5 minutes.
function computeMinTime(maxTimeMs) {
    const bucketRoundingMs = bucketMaxSpanSeconds * 1000;
    const bucketStartMs = Math.floor(maxTimeMs / bucketRoundingMs) * bucketRoundingMs;
    return new Date(Math.max(maxTimeMs - 5 * 60 * 1000, bucketStartMs + 1000));
}

const testCase = (testFn) => {
    const coll = testDB.getCollection("ts");
    assert.commandWorked(
        testDB.createCollection(coll.getName(), {
            timeseries: {
                timeField: timeFieldName,
                metaField: metaFieldName,
                bucketMaxSpanSeconds: bucketMaxSpanSeconds,
                bucketRoundingSeconds: bucketMaxSpanSeconds,
            },
            expireAfterSeconds: expireAfterSeconds,
        }),
    );

    testFn(coll);
    assert(coll.drop());
};

testCase((coll) => {
    // Insert two measurements that end up in the same bucket, but where the minimum is earlier.
    // Expect that the TTL monitor does not delete the data even though the bucket minimum
    // is past the expiry.
    const maxTime = new Date();
    const minTime = computeMinTime(maxTime.getTime());
    assert.commandWorked(coll.insert({[timeFieldName]: minTime, [metaFieldName]: "localhost"}));
    assert.commandWorked(coll.insert({[timeFieldName]: maxTime, [metaFieldName]: "localhost"}));
    assert.eq(2, coll.find().itcount());
    assert.eq(1, getTimeseriesCollForRawOps(testDB, coll).find().rawData().itcount());

    TTLUtil.waitForPass(coll.getDB("test"));
    assert.eq(2, coll.find().itcount());
    assert.eq(1, getTimeseriesCollForRawOps(testDB, coll).find().rawData().itcount());
});

testCase((coll) => {
    // Insert two measurements that end up in the same bucket and both are older than the TTL
    // expiry. Expect that the TTL monitor does not delete the data even though the bucket minimum
    // is past the expiry because it is waiting for the maximum bucket range to elapse.
    //
    // Anchor the measurements to the start of the current aligned bucket to keep the test
    // deterministic.
    const bucketSpanMs = bucketMaxSpanSeconds * 1000;
    const minOffsetMs = 1000 * (expireAfterSeconds + 3);
    // Both measurements must be older than expireAfterSeconds, i.e. at least minOffsetMs into the
    // current bucket. Right after a boundary this takes a few seconds; no other wait is needed.
    assert.soon(
        () => Date.now() % bucketSpanMs > minOffsetMs,
        "Timed out waiting past bucket start",
    );
    const bucketStartMs = Math.floor(Date.now() / bucketSpanMs) * bucketSpanMs;
    const minTime = new Date(bucketStartMs + 1000);
    const maxTime = new Date(bucketStartMs + 2000);
    assert.commandWorked(coll.insert({[timeFieldName]: minTime, [metaFieldName]: "localhost"}));
    assert.commandWorked(coll.insert({[timeFieldName]: maxTime, [metaFieldName]: "localhost"}));
    assert.eq(2, coll.find().itcount());
    assert.eq(1, getTimeseriesCollForRawOps(testDB, coll).find().rawData().itcount());

    TTLUtil.waitForPass(coll.getDB("test"));
    assert.eq(2, coll.find().itcount());
    assert.eq(1, getTimeseriesCollForRawOps(testDB, coll).find().rawData().itcount());
});

testCase((coll) => {
    // Insert two measurements that end up in the same bucket and both are older than the TTL
    // expiry and the maximum bucket range. Expect that the TTL monitor deletes the data because
    // the bucket minimum is past the expiry plus the maximum bucket range.
    const maxTime = new Date(new Date().getTime() - olderThanSpanMs);
    const minTime = computeMinTime(maxTime.getTime());
    assert.commandWorked(coll.insert({[timeFieldName]: minTime, [metaFieldName]: "localhost"}));
    assert.commandWorked(coll.insert({[timeFieldName]: maxTime, [metaFieldName]: "localhost"}));

    TTLUtil.waitForPass(coll.getDB("test"));
    assert.eq(0, coll.find().itcount());
    assert.eq(0, getTimeseriesCollForRawOps(testDB, coll).find().rawData().itcount());
});

testCase((coll) => {
    // Insert two measurements using insertMany that end up in the same bucket, but where the
    // minimum is earlier. Expect that the TTL monitor does not delete the data even though the
    // bucket minimum is past the expiry.
    const maxTime = new Date();
    const minTime = computeMinTime(maxTime.getTime());
    assert.commandWorked(
        coll.insertMany([
            {[timeFieldName]: minTime, [metaFieldName]: "localhost"},
            {[timeFieldName]: maxTime, [metaFieldName]: "localhost"},
        ]),
    );

    assert.eq(2, coll.find().itcount());
    assert.eq(1, getTimeseriesCollForRawOps(testDB, coll).find().rawData().itcount());

    TTLUtil.waitForPass(coll.getDB("test"));
    assert.eq(2, coll.find().itcount());
    assert.eq(1, getTimeseriesCollForRawOps(testDB, coll).find().rawData().itcount());
});

testCase((coll) => {
    // Insert two measurements with insertMany that end up in the same bucket and both are older
    // than the TTL expiry and the maximum bucket range. Expect that the TTL monitor deletes the
    // data because the bucket minimum is past the expiry plus the maximum bucket range.
    const maxTime = new Date(new Date().getTime() - olderThanSpanMs);
    const minTime = computeMinTime(maxTime.getTime());
    assert.commandWorked(
        coll.insertMany([
            {[timeFieldName]: minTime, [metaFieldName]: "localhost"},
            {[timeFieldName]: maxTime, [metaFieldName]: "localhost"},
        ]),
    );

    TTLUtil.waitForPass(coll.getDB("test"));
    assert.eq(0, coll.find().itcount());
    assert.eq(0, getTimeseriesCollForRawOps(testDB, coll).find().rawData().itcount());
});

testCase((coll) => {
    // Inserts measurements that fall into extended time range. Make sure TTL is able to make
    // progress in the presence of these dates. All inserts fall into separate buckets.

    const nowTime = new Date();

    assert.commandWorked(
        coll.insertMany([
            // This date is sorted at the end of the _id index and is eligible for TTL deletion
            {[timeFieldName]: new ISODate("1969-12-31T23:59:59"), [metaFieldName]: "localhost"},
            // This date is sorted at the beginning of the _id index but is NOT eligible for TTL
            // deletion
            {[timeFieldName]: new ISODate("2038-01-19T03:15:00"), [metaFieldName]: "localhost"},
            // This date is sorted at the end of the _id index but is NOT eligible for TTL deletion
            {[timeFieldName]: new ISODate("2106-02-07T06:29:00"), [metaFieldName]: "localhost"},
            // Insert at the current time. Its bucket _id is at most one span old, so it is never
            // older than the TTL cutoff (now - expireAfterSeconds - bucketMaxSpanSeconds) and
            // survives.
            {
                [timeFieldName]: nowTime,
                [metaFieldName]: "localhost",
            },
            // Insert earlier than the bucket span. This is eligible for deletion.
            {
                [timeFieldName]: new Date(
                    nowTime.getTime() - 1000 * bucketMaxSpanSeconds - 1000 * 5 * 60,
                ),
                [metaFieldName]: "localhost",
            },
        ]),
    );

    TTLUtil.waitForPass(coll.getDB("test"));
    assert.eq(3, coll.find().itcount());
    assert.eq(3, getTimeseriesCollForRawOps(testDB, coll).find().rawData().itcount());
});

// Make a collection TTL using collMod. Ensure data expires correctly.
(function newlyTTLWithCollMod() {
    const coll = testDB.getCollection("ts");
    assert.commandWorked(
        testDB.createCollection(coll.getName(), {
            timeseries: {
                timeField: timeFieldName,
                metaField: metaFieldName,
                bucketMaxSpanSeconds: bucketMaxSpanSeconds,
                bucketRoundingSeconds: bucketMaxSpanSeconds,
            },
        }),
    );

    // Insert two measurements that end up in the same bucket and both are older than the TTL
    // expiry and the maximum bucket range.
    const maxTime = new Date(new Date().getTime() - olderThanSpanMs);
    const minTime = computeMinTime(maxTime.getTime());
    assert.commandWorked(coll.insert({[timeFieldName]: minTime, [metaFieldName]: "localhost"}));
    assert.commandWorked(coll.insert({[timeFieldName]: maxTime, [metaFieldName]: "localhost"}));

    assert.eq(2, coll.find().itcount());
    assert.eq(1, getTimeseriesCollForRawOps(testDB, coll).find().rawData().itcount());

    // Make the collection TTL and expect the data to be deleted because the bucket minimum is past
    // the expiry plus the maximum bucket range.
    assert.commandWorked(
        testDB.runCommand({
            collMod: "ts",
            expireAfterSeconds: expireAfterSeconds,
        }),
    );

    TTLUtil.waitForPass(coll.getDB("test"));
    assert.eq(0, coll.find().itcount());
    assert.eq(0, getTimeseriesCollForRawOps(testDB, coll).find().rawData().itcount());
})();

MongoRunner.stopMongod(conn);
