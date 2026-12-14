/**
 * Tests inserting sample data into a time-series collection.
 * This test is for the simple case of only one measurement per bucket.
 * @tags: [
 *   # This test depends on certain writes ending up in the same bucket. Stepdowns
 *   # may result in writes splitting between two primaries, and thus different buckets.
 *   does_not_support_stepdowns,
 *   # We need a timeseries collection.
 *   requires_timeseries,
 *   # This test relies on the bucket size/count being the default values, which can be fuzzed by
 *   # the config fuzzer.
 *   does_not_support_config_fuzzer
 * ]
 */
import {getTimeseriesCollForRawOps} from "jstests/core/libs/raw_operation_utils.js";
import {TimeseriesTest} from "jstests/core/timeseries/libs/timeseries.js";

TimeseriesTest.run((insert) => {
    const coll = db[jsTestName()];
    coll.drop();

    const timeFieldName = "time";
    assert.commandWorked(
        db.createCollection(coll.getName(), {
            timeseries: {
                timeField: timeFieldName,
                bucketMaxSpanSeconds: 3600,
                bucketRoundingSeconds: 3600,
            },
        }),
    );
    TimeseriesTest.createTimeFieldIndexToAllowBucketsReopening(coll);

    Random.setRandomSeed();
    const numHosts = 10;
    const hosts = TimeseriesTest.generateHosts(numHosts);

    /**
     * Updates min and max values in expected control document in bucket with most recent
     * measurement. Use bsonWoCompare() to handle non-numerical values (such as ObjectId() for _id).
     */
    function updateControlDoc(controlDoc, key, newVal) {
        if (!controlDoc.min.hasOwnProperty(key)) {
            if (key === timeFieldName) {
                controlDoc.min[key] = new Date(newVal - (newVal % 3600000));
            } else {
                controlDoc.min[key] = newVal;
            }
        } else if (bsonWoCompare(newVal, controlDoc.min[key]) < 0) {
            controlDoc.min[key] = newVal;
        }
        if (!controlDoc.max.hasOwnProperty(key)) {
            controlDoc.max[key] = newVal;
        } else if (bsonWoCompare(newVal, controlDoc.max[key]) > 0) {
            controlDoc.max[key] = newVal;
        }
    }

    const numDocs = 100;
    const expectedBucketDoc = {
        control: {
            version: TimeseriesTest.BucketVersion.kUncompressed,
            min: {},
            max: {},
        },
        // no 'meta' field defined.
        data: {},
    };

    // Fixed bucketing aligns buckets to the hour, so measurements stamped with the wall clock would
    // split across two buckets if the test ran across an hour boundary. Stamp the measurements
    // 1 second apart, starting at the middle of the previous hour, so they always share a bucket.
    const bucketSpanMs = 3600 * 1000;
    const firstTimeMs = Math.floor(Date.now() / bucketSpanMs) * bucketSpanMs - bucketSpanMs / 2;

    for (let i = 0; i < numDocs; i++) {
        const host = TimeseriesTest.getRandomElem(hosts);
        TimeseriesTest.updateUsages(host.fields);

        // Ignore host.tags because we did not provide 'metaField' during collection creation.
        const t = new Date(firstTimeMs + i * 1000);
        const doc = Object.assign({_id: i, [timeFieldName]: t}, host.fields);

        jsTestLog("Inserting doc into time-series collection: " + i + ": " + tojson(doc));
        let start = new Date();
        assert.commandWorked(insert(coll, doc));
        jsTestLog(
            "Insertion took " +
                (new Date().getTime() - start.getTime()) +
                " ms. Retrieving doc: " +
                i,
        );
        start = new Date();
        const docFromView = coll.findOne({_id: doc._id});
        assert(
            docFromView,
            "inserted doc missing from time-series collection: " + i + ": " + tojson(doc),
        );
        jsTestLog(
            "Doc retrieval took " +
                (new Date().getTime() - start.getTime()) +
                " ms. Fetched doc: " +
                i +
                ": " +
                tojson(docFromView),
        );
        assert.docEq(doc, docFromView, "Invalid doc retrieved: " + i);

        // Update expected control min/max and data in bucket.
        Object.keys(doc).forEach((key) => {
            updateControlDoc(expectedBucketDoc.control, key, doc[key]);
        });
        Object.keys(doc).forEach((key) => {
            if (!expectedBucketDoc.data.hasOwnProperty(key)) {
                expectedBucketDoc.data[key] = {};
            }
            expectedBucketDoc.data[key][i] = doc[key];
        });
    }

    // Check measurements.
    const userDocs = coll.find().toArray();
    assert.eq(numDocs, userDocs.length, userDocs);

    // Check buckets.
    const bucketDocs = getTimeseriesCollForRawOps(coll).find().rawData().toArray();

    if (!TimeseriesTest.canAssumeCanonicalTimeseriesBucketsLayout()) {
        assert.gte(bucketDocs.length, 1, bucketDocs);
        return;
    }

    assert.eq(1, bucketDocs.length, bucketDocs);
    const bucketDoc = bucketDocs[0];
    TimeseriesTest.decompressBucket(bucketDoc);

    jsTestLog("Bucket document: " + tojson(bucketDoc));
    assert.docEq(
        expectedBucketDoc.control.min,
        bucketDoc.control.min,
        "invalid min in bucket: " + tojson(bucketDoc),
    );
    assert.docEq(
        expectedBucketDoc.control.max,
        bucketDoc.control.max,
        "invalid max in bucket: " + tojson(bucketDoc),
    );
    Object.keys(expectedBucketDoc.data).forEach((key) => {
        assert.docEq(
            expectedBucketDoc.data[key],
            bucketDoc.data[key],
            "invalid bucket data for field " + key + ": " + tojson(bucketDoc),
        );
    });
});
