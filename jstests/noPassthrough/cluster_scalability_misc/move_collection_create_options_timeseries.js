/*
 * Tests moveCollection and reshardCollection commands with time-series collections created with
 * the various bucketing options. Split from move_collection_create_options.js to keep the
 * individual tests short enough to run within the test timeout.
 */
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {
    insertDocuments,
    runTestCases,
    validateCollection,
} from "jstests/noPassthrough/cluster_scalability_misc/libs/move_collection_create_options_util.js";

/*
 * Builds a timeseries test case. 'tsOptions' are merged on top of {timeField: "x", metaField: "y"}
 * in the create command, 'expectedTsOptions' are the 'timeseries.*' options expected from
 * listCollections, as {legacy, fixed} depending on whether featureFlagFixedBucketingDefault is
 * enabled, 'extraCreateOptions' are additional top-level create options (e.g.
 * expireAfterSeconds), 'extraExpectedCollOpts' are additional top-level expected options and
 * 'secondaryIndexes' are created after the collection.
 */
function makeTimeseriesTestCase({
    name,
    tsOptions = {},
    expectedTsOptions,
    extraCreateOptions = {},
    extraExpectedCollOpts = {},
    secondaryIndexes = [],
}) {
    const baseExpectedCollOpts = {
        "timeseries.timeField": "x",
        "timeseries.metaField": "y",
        ...extraExpectedCollOpts,
    };
    return {
        name,
        shouldSkip: (conn) => !FeatureFlagUtil.isEnabled(conn, "ReshardingForTimeseries"),
        createCollection: (conn, dbName, collName) => {
            const db = conn.getDB(dbName);
            assert.commandWorked(
                db.runCommand({
                    create: collName,
                    timeseries: {timeField: "x", metaField: "y", ...tsOptions},
                    ...extraCreateOptions,
                }),
            );
            for (const {key, options} of secondaryIndexes) {
                assert.commandWorked(db.getCollection(collName).createIndex(key, options));
            }
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            const expectedCollOpts = {...baseExpectedCollOpts};
            const fixedBucketingDefaultEnabled = FeatureFlagUtil.isPresentAndEnabled(
                conn.getDB("admin"),
                "FixedBucketingDefault",
            );
            const expectedTs = fixedBucketingDefaultEnabled
                ? expectedTsOptions.fixed
                : expectedTsOptions.legacy;
            for (const [k, v] of Object.entries(expectedTs)) {
                expectedCollOpts["timeseries." + k] = v;
            }
            validateCollection(
                conn,
                dbName,
                collName,
                shardKey && shardKey.y ? {meta: 1} : shardKey,
                {
                    expectedCollOpts,
                    expectedIndexes: secondaryIndexes.map(({key, options}) => ({
                        key,
                        name: options.name,
                    })),
                },
            );
        },
    };
}

const timeseriesTestCases = [
    makeTimeseriesTestCase({
        name: "timeseries",
        expectedTsOptions: {
            legacy: {granularity: "seconds", bucketMaxSpanSeconds: 3600},
            fixed: {bucketMaxSpanSeconds: 3600, bucketRoundingSeconds: 3600},
        },
    }),
    makeTimeseriesTestCase({
        name: "timeseriesGranularitySeconds",
        tsOptions: {granularity: "seconds"},
        expectedTsOptions: {
            legacy: {granularity: "seconds", bucketMaxSpanSeconds: 3600},
            fixed: {bucketMaxSpanSeconds: 3600, bucketRoundingSeconds: 3600},
        },
    }),
    makeTimeseriesTestCase({
        name: "timeseriesGranularityMinutes",
        tsOptions: {granularity: "minutes"},
        expectedTsOptions: {
            legacy: {granularity: "minutes", bucketMaxSpanSeconds: 86400},
            fixed: {bucketMaxSpanSeconds: 86400, bucketRoundingSeconds: 86400},
        },
    }),
    makeTimeseriesTestCase({
        name: "timeseriesGranularityHours",
        tsOptions: {granularity: "hours"},
        expectedTsOptions: {
            legacy: {granularity: "hours", bucketMaxSpanSeconds: 2592000},
            fixed: {bucketMaxSpanSeconds: 2592000, bucketRoundingSeconds: 2592000},
        },
    }),
    makeTimeseriesTestCase({
        name: "timeseriesCustomBucketing",
        tsOptions: {bucketMaxSpanSeconds: 7200, bucketRoundingSeconds: 7200},
        expectedTsOptions: {
            legacy: {bucketMaxSpanSeconds: 7200},
            fixed: {bucketMaxSpanSeconds: 7200, bucketRoundingSeconds: 7200},
        },
    }),
    makeTimeseriesTestCase({
        name: "timeseriesExpireAfterSeconds",
        extraCreateOptions: {expireAfterSeconds: 5 * 3600},
        expectedTsOptions: {
            legacy: {granularity: "seconds", bucketMaxSpanSeconds: 3600},
            fixed: {bucketMaxSpanSeconds: 3600, bucketRoundingSeconds: 3600},
        },
        extraExpectedCollOpts: {expireAfterSeconds: 5 * 3600},
    }),
    makeTimeseriesTestCase({
        name: "timeseriesGranularityAndExpireAfterSeconds",
        tsOptions: {granularity: "minutes"},
        extraCreateOptions: {expireAfterSeconds: 7 * 86400},
        expectedTsOptions: {
            legacy: {granularity: "minutes", bucketMaxSpanSeconds: 86400},
            fixed: {bucketMaxSpanSeconds: 86400, bucketRoundingSeconds: 86400},
        },
        extraExpectedCollOpts: {expireAfterSeconds: 7 * 86400},
    }),
    makeTimeseriesTestCase({
        name: "timeseriesCustomBucketingAndExpireAfterSeconds",
        tsOptions: {bucketMaxSpanSeconds: 7200, bucketRoundingSeconds: 7200},
        extraCreateOptions: {expireAfterSeconds: 86400},
        expectedTsOptions: {
            legacy: {bucketMaxSpanSeconds: 7200},
            fixed: {bucketMaxSpanSeconds: 7200, bucketRoundingSeconds: 7200},
        },
        extraExpectedCollOpts: {expireAfterSeconds: 86400},
    }),
    makeTimeseriesTestCase({
        name: "timeseriesSecondaryIndexes",
        expectedTsOptions: {
            legacy: {granularity: "seconds", bucketMaxSpanSeconds: 3600},
            fixed: {bucketMaxSpanSeconds: 3600, bucketRoundingSeconds: 3600},
        },
        secondaryIndexes: [
            {key: {y: 1, x: -1}, options: {name: "meta_time_idx"}},
            {key: {x: -1}, options: {name: "time_idx"}},
        ],
    }),
    makeTimeseriesTestCase({
        name: "timeseriesGranularityMinutesWithSecondaryIndex",
        tsOptions: {granularity: "minutes"},
        extraCreateOptions: {expireAfterSeconds: 86400},
        expectedTsOptions: {
            legacy: {granularity: "minutes", bucketMaxSpanSeconds: 86400},
            fixed: {bucketMaxSpanSeconds: 86400, bucketRoundingSeconds: 86400},
        },
        extraExpectedCollOpts: {expireAfterSeconds: 86400},
        secondaryIndexes: [{key: {y: 1, x: -1}, options: {name: "meta_time_idx"}}],
    }),
];

runTestCases(timeseriesTestCases);
