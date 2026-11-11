/**
 * Tests that the strict time-series bucket validator rejects a v1 (uncompressed) bucket that has
 * any 'control.count'. A legal v1 bucket carries no 'control.count'.
 *
 * @tags: [requires_fcv_62]
 */

const timeField = "t";
const metaField = "m";
const minTime = ISODate("2024-01-01T00:00:00Z");
const maxTime = ISODate("2024-01-01T00:01:00Z");
const numMeasurements = 2;

// Manually crafting buckets is discouraged, but necessary to plant an incorrect 'control.count'.
// Pass 'undefined' to omit the field.
function makeV1Bucket(controlCount) {
    const bucketIdPrefix = Math.floor(minTime.getTime() / 1000).toString(16).padStart(8, "0");
    const control = {
        version: 1,
        min: {[timeField]: minTime, temp: 5},
        max: {[timeField]: maxTime, temp: 500},
    };
    if (controlCount !== undefined) {
        control.count = controlCount;
    }
    return {
        _id: new ObjectId(bucketIdPrefix + "0102030405060708"),
        control,
        meta: {sensorId: 1},
        data: {
            [timeField]: {"0": minTime, "1": maxTime},
            temp: {"0": 5, "1": 500},
        },
    };
}

const conn = MongoRunner.runMongod();
const db = conn.getDB(jsTestName());
const admin = conn.getDB("admin");

let testCount = 0;
function newColl() {
    const name = "coll" + ++testCount;
    assert.commandWorked(db.createCollection(name, {timeseries: {timeField, metaField}}));
    return {coll: db.getCollection(name), buckets: db.getCollection("system.buckets." + name)};
}

jsTestLog("Accepts a v1 bucket with no control.count");
{
    const {coll, buckets} = newColl();
    assert.commandWorked(buckets.insert(makeV1Bucket(undefined)));
    assert(coll.drop());
}

jsTestLog("Rejects an insert with any control.count");
for (const [description, count] of [["equal to the measurement count", numMeasurements],
                                    ["larger than the measurements", 999],
                                    ["smaller than the measurements", 1],
                                    ["zero", 0],
                                    ["huge", NumberLong("1125899906842624")],
                                    ["negative", -2],
                                    ["non-numeric", "2"],
                                    ["fractional", 2.5],
                                    ["NaN", NaN],
                                    ["infinite", Infinity],
                                    ["a huge double", 1e300],
]) {
    const {buckets} = newColl();
    assert.commandFailedWithCode(
        buckets.insert(makeV1Bucket(count)), ErrorCodes.DocumentValidationFailure, description);
    assert.eq(0, buckets.find().itcount(), description);
}

jsTestLog("Rejects an update that adds a bad control.count to a valid v1 bucket");
{
    const {coll, buckets} = newColl();
    const bucket = makeV1Bucket(undefined);
    assert.commandWorked(buckets.insert(bucket));
    assert.commandFailedWithCode(buckets.update({_id: bucket._id}, {$set: {"control.count": 999}}),
                                 ErrorCodes.DocumentValidationFailure);
    assert(coll.drop());
}

jsTestLog("validate flags a stored v1 bucket with any control.count");
function setStrictBucketValidator(enabled) {
    assert.commandWorked(
        admin.runCommand({setParameter: 1, timeseriesDisableStrictBucketValidator: !enabled}));
}

for (const count of [numMeasurements, 999]) {
    // Run validate with the strict write-path validator both on and off. With it on, the bucket
    // also fails the collection's schema validation; with it off, only validate's own time-series
    // consistency check can flag it.
    for (const strictValidatorOnForValidate of [true, false]) {
        const description =
            "count: " + count + ", strict validator: " + strictValidatorOnForValidate;
        const {coll, buckets} = newColl();

        // Plant the bad bucket with the strict validator off, as if it predates the write-path
        // check.
        setStrictBucketValidator(false);
        try {
            assert.commandWorked(buckets.insert(makeV1Bucket(count)));
            setStrictBucketValidator(strictValidatorOnForValidate);

            const res = assert.commandWorked(buckets.validate());
            assert(!res.valid, description + " " + tojson(res));
            assert.eq(1, res.nNonCompliantDocuments, description + " " + tojson(res));
        } finally {
            setStrictBucketValidator(true);
            // Drop the corrupt bucket so the validation run at shutdown does not fail on it.
            assert(coll.drop());
        }
    }
}

jsTestLog("validate accepts a stored v1 bucket with no control.count");
for (const strictValidatorOnForValidate of [true, false]) {
    const {coll, buckets} = newColl();
    assert.commandWorked(buckets.insert(makeV1Bucket(undefined)));
    setStrictBucketValidator(strictValidatorOnForValidate);
    try {
        const res = assert.commandWorked(buckets.validate());
        assert(res.valid, "strict validator: " + strictValidatorOnForValidate + " " + tojson(res));
        assert.eq(0, res.nNonCompliantDocuments, tojson(res));
    } finally {
        setStrictBucketValidator(true);
        assert(coll.drop());
    }
}

MongoRunner.stopMongod(conn);
