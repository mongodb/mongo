/**
 * Tests that the strict time-series bucket validator rejects a v1 (uncompressed) bucket that has
 * any 'control.count'. A legal v1 bucket carries no 'control.count'.
 *
 * Also tests that 'validate' flags such a bucket when it was written with the strict validator off.
 *
 * @tags: [requires_fcv_62]
 */

import {TimeseriesTest} from "jstests/core/timeseries/libs/timeseries.js";
import {after, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {getRawOperationSpec, getTimeseriesCollForRawOps} from "jstests/libs/raw_operation_utils.js";

const timeField = "t";
const metaField = "m";
const minTime = ISODate("2024-01-01T00:00:00Z");
const maxTime = ISODate("2024-01-01T00:01:00Z");
const numMeasurements = 2;

// Manually crafting buckets is discouraged, but necessary to plant an incorrect 'control.count'.
// Pass 'undefined' to omit the field.
function makeV1Bucket(controlCount) {
    const bucketIdPrefix = Math.floor(minTime.getTime() / 1000)
        .toString(16)
        .padStart(8, "0");
    const control = {
        version: TimeseriesTest.BucketVersion.kUncompressed,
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

describe("Strict bucket validator rejects control.count on v1 buckets", function () {
    before(function () {
        this.conn = MongoRunner.runMongod();
        this.db = this.conn.getDB(jsTestName());
        this.testCount = 0;
    });

    beforeEach(function () {
        this.coll = this.db.getCollection("coll" + ++this.testCount);
        assert.commandWorked(
            this.db.createCollection(this.coll.getName(), {
                timeseries: {timeField, metaField},
            }),
        );
        this.bucketsColl = getTimeseriesCollForRawOps(this.db, this.coll);
    });

    after(function () {
        MongoRunner.stopMongod(this.conn);
    });

    it("accepts a v1 bucket with no control.count", function () {
        assert.commandWorked(
            this.bucketsColl.insert(makeV1Bucket(undefined), getRawOperationSpec(this.db)),
        );
    });

    for (const [description, count] of [
        ["equal to the measurement count", numMeasurements],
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
        it("rejects an insert with a control.count that is " + description, function () {
            assert.commandFailedWithCode(
                this.bucketsColl.insert(makeV1Bucket(count), getRawOperationSpec(this.db)),
                ErrorCodes.DocumentValidationFailure,
            );
            assert.eq(0, this.bucketsColl.find().rawData().itcount());
        });
    }

    it("rejects an update that adds a bad control.count to a valid v1 bucket", function () {
        const bucket = makeV1Bucket(undefined);
        assert.commandWorked(this.bucketsColl.insert(bucket, getRawOperationSpec(this.db)));
        assert.commandFailedWithCode(
            this.bucketsColl.update(
                {_id: bucket._id},
                {$set: {"control.count": 999}},
                getRawOperationSpec(this.db),
            ),
            ErrorCodes.DocumentValidationFailure,
        );
    });

    it("rejects any control.count even with the less strict validator enabled", function () {
        const admin = this.conn.getDB("admin");
        const original = assert.commandWorked(
            admin.runCommand({getParameter: 1, timeseriesLessStrictBucketValidator: 1}),
        ).timeseriesLessStrictBucketValidator;
        assert.commandWorked(
            admin.runCommand({setParameter: 1, timeseriesLessStrictBucketValidator: true}),
        );
        try {
            for (const count of [
                numMeasurements,
                999,
                NumberLong("1125899906842624"),
                "2",
                NaN,
                2.5,
            ]) {
                assert.commandFailedWithCode(
                    this.bucketsColl.insert(makeV1Bucket(count), getRawOperationSpec(this.db)),
                    ErrorCodes.DocumentValidationFailure,
                    "count: " + count,
                );
            }
            assert.eq(0, this.bucketsColl.find().rawData().itcount());
        } finally {
            assert.commandWorked(
                admin.runCommand({
                    setParameter: 1,
                    timeseriesLessStrictBucketValidator: original,
                }),
            );
        }
    });

    for (const count of [numMeasurements, 999]) {
        it("validate flags a stored v1 bucket with control.count " + count, function () {
            const bucket = makeV1Bucket(count);

            // Plant the bad bucket with the strict validator off, then turn it back on.
            const admin = this.conn.getDB("admin");
            assert.commandWorked(
                admin.runCommand({setParameter: 1, timeseriesDisableStrictBucketValidator: true}),
            );
            try {
                assert.commandWorked(this.bucketsColl.insert(bucket, getRawOperationSpec(this.db)));
            } finally {
                assert.commandWorked(
                    admin.runCommand({
                        setParameter: 1,
                        timeseriesDisableStrictBucketValidator: false,
                    }),
                );
            }

            try {
                const res = assert.commandWorked(this.coll.validate());
                assert(
                    !res.valid,
                    "validate should flag the v1 bucket with control.count " + count,
                    {res},
                );
                assert.eq(1, res.nNonCompliantDocuments, {res});
            } finally {
                // Drop the corrupt bucket so the validation run at shutdown does not fail on it.
                assert(this.coll.drop());
            }
        });
    }
});
