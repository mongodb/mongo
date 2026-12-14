/**
 * Tests that the validate command checks data consistencies of the fixedBucketing field.
 *
 * Two scenarios, each tested for two bucketing configurations. `fixedBucketing` is always set
 * explicitly on the collection so the test does not depend on its default value:
 *
 * 1. fixedBucketing: false — validate passes regardless of bucket alignment.
 * 2. fixedBucketing: true — correct bucket passes, misaligned bucket fails.
 *
 * Raw bucket inserts are used throughout so the test does not depend on collMod or any failpoint
 * to create the inconsistent state.
 *
 * @tags: [
 *   featureFlagFixedBucketingCatalog,
 * ]
 */

import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {getRawOperationSpec, getTimeseriesCollForRawOps} from "jstests/libs/raw_operation_utils.js";

// Raw bucket inserts deliberately construct misaligned buckets to be caught by validate() later.
// timeseriesLessStrictBucketValidator relaxes the write-path document validator (which otherwise
// enforces the same fixed-bucketing rounding invariant) so those inserts succeed; it does not
// affect the validate() command itself.
const conn = MongoRunner.runMongod({setParameter: {timeseriesLessStrictBucketValidator: true}});
const db = conn.getDB(jsTestName());

let testCount = 0;

function makeCollName() {
    return jsTestName() + "_" + testCount++;
}

// Returns an ObjectId whose embedded timestamp matches `date`.
function makeOidForTimestamp(date) {
    const secs = Math.floor(date.getTime() / 1000);
    return new ObjectId(secs.toString(16).padStart(8, "0") + "0000000000000000");
}

// Constructs a minimal v1 (uncompressed) bucket with a single measurement at `minDate`.
function makeBucketDoc(minDate) {
    return {
        _id: makeOidForTimestamp(minDate),
        control: {
            version: NumberInt(1),
            min: {timestamp: minDate},
            max: {timestamp: minDate},
            count: NumberInt(1),
        },
        meta: {sensorId: 1},
        data: {timestamp: {0: minDate}},
    };
}

function createColl(name, tsParams) {
    db.getCollection(name).drop();
    assert.commandWorked(db.createCollection(name, {timeseries: tsParams}));
    return db.getCollection(name);
}

function insertRawBucket(coll, bucket) {
    assert.commandWorked(
        getTimeseriesCollForRawOps(db, coll).insertOne(bucket, getRawOperationSpec(db)),
    );
}

// Runs the test scenarios for a given bucketing configuration.
// `consistentMin` rounds to itself under `bucketingParams`.
// `inconsistentMin` does not round to itself under `bucketingParams`.
// `alignmentChecked` is false when `bucketingParams` yields a layout whose alignment validate()
// cannot check even with fixedBucketing: true (bucketMaxSpanSeconds != bucketRoundingSeconds).
function runScenarios(bucketingParams, consistentMin, inconsistentMin, alignmentChecked = true) {
    const baseParams = {timeField: "timestamp", metaField: "metadata", ...bucketingParams};

    // fixedBucketing: false — no alignment check is performed, so both buckets pass.
    jsTest.log.info("fixedBucketing:false — both buckets expected to pass.");
    {
        const paramsOff = {...baseParams, fixedBucketing: false};
        const coll1 = createColl(makeCollName(), paramsOff);
        insertRawBucket(coll1, makeBucketDoc(consistentMin));
        assert(coll1.validate().valid, "consistent bucket failed validate unexpectedly");

        const coll2 = createColl(makeCollName(), paramsOff);
        insertRawBucket(coll2, makeBucketDoc(inconsistentMin));
        assert(coll2.validate().valid, "inconsistent bucket failed validate unexpectedly");
    }

    if (!alignmentChecked) {
        return;
    }

    // fixedBucketing: true — correct bucket passes, misaligned bucket fails.
    const paramsOn = {...baseParams, fixedBucketing: true};

    jsTest.log.info("fixedBucketing:true: consistent bucket — expect valid.");
    {
        const coll = createColl(makeCollName(), paramsOn);
        insertRawBucket(coll, makeBucketDoc(consistentMin));
        const res = coll.validate();
        assert(res.valid, "consistent bucket failed validate unexpectedly", {res});
    }

    jsTest.log.info("fixedBucketing:true: misaligned bucket — expect validate error.");
    {
        const coll = createColl(makeCollName(), paramsOn);
        insertRawBucket(coll, makeBucketDoc(inconsistentMin));
        const res = coll.validate();
        assert(!res.valid, "misaligned bucket passed validate unexpectedly", {res});
        assert.contains(
            "A time series bucketing parameter was changed in this collection but fixedBucketing is true. " +
                "For more info, see logs with log id 9175400.",
            res.errors,
        );
    }
}

// With featureFlagFixedBucketingDefault on, granularity-only collections use the non-overlapping
// layout (span == rounding == 3600s for "seconds"), so validate() checks alignment to the hour.
// With it off they use the legacy layout (no bucketRoundingSeconds), where it cannot.
jsTest.log.info("Testing fixedBucketing consistency check for granularity bucketing parameter.");
runScenarios(
    /* bucketingParams= */ {granularity: "seconds"},
    /* consistentMin= */ ISODate("2024-04-01T13:00:00.000Z"),
    /* inconsistentMin= */ ISODate("2024-04-01T13:25:30.000Z"),
    /* alignmentChecked= */ FeatureFlagUtil.isPresentAndEnabled(db, "FixedBucketingDefault"),
);

// 240s (4-minute) rounding. 13:24:00Z is consistent; 13:25:30Z rounds to 13:24:00Z.
jsTest.log.info(
    "Testing fixedBucketing consistency check for bucketRoundingSeconds and " +
        "bucketMaxSpanSeconds bucketing parameters.",
);
runScenarios(
    /* bucketingParams= */ {bucketMaxSpanSeconds: 240, bucketRoundingSeconds: 240},
    /* consistentMin= */ ISODate("2024-04-01T13:24:00.000Z"),
    /* inconsistentMin= */ ISODate("2024-04-01T13:25:30.000Z"),
);

MongoRunner.stopMongod(conn, null, {skipValidation: true});
