/*
 * Shared helpers for the move_collection_create_options*.js tests, which run moveCollection and
 * reshardCollection against collections created with a variety of collection options.
 */
import {getTimeseriesCollForDDLOps} from "jstests/core/timeseries/libs/viewless_timeseries_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

export const maxCount = 100;
export const maxBytes = 100 * Object.bsonsize(makeDocument(0));
const shardKey0 = {
    x: 1,
};
const shardKey1 = {
    y: 1,
};

export function makeDocument(val) {
    return {_id: val, x: new Date(), y: val, z: NumberInt(val)};
}

export function insertDocuments(
    conn,
    dbName,
    collName,
    {useBatch} = {
        useBatch: true,
    },
) {
    const shouldEncrypt = conn.getAutoEncryptionOptions() !== undefined;
    const coll = conn.getDB(dbName).getCollection(collName);
    const docs = [];
    for (let i = 0; i < maxCount; i++) {
        const doc = makeDocument(i);
        if (!useBatch) {
            assert.commandWorked(shouldEncrypt ? coll.einsert(doc) : coll.insert(doc));
        } else {
            docs.push(doc);
        }
    }
    if (useBatch) {
        assert.commandWorked(shouldEncrypt ? coll.einsert(docs) : coll.insert(docs));
    }
}

function getDottedField(doc, fieldName) {
    let val = doc;
    const fieldNames = fieldName.split(".");
    for (let i = 0; i < fieldNames.length; i++) {
        val = val[fieldNames[i]];
    }
    return val;
}

export function validateCollection(
    conn,
    dbName,
    collName,
    shardKey,
    {expectedCollOpts, expectedIndexes, expectNoShardingMetadata} = {},
) {
    const db = conn.getDB(dbName);
    const coll = db.getCollection(collName);

    // Validate collection options.
    const listCollectionsDoc = coll.exists();
    jsTest.log("*** Checking expectedCollOpts " + tojson({listCollectionsDoc, expectedCollOpts}));
    for (let fieldName in expectedCollOpts) {
        const actual = getDottedField(listCollectionsDoc.options, fieldName);
        const expected = expectedCollOpts[fieldName];
        assert.eq(bsonUnorderedFieldsCompare(actual, expected), 0, {fieldName, actual, expected});
    }
    assert.eq(coll.countDocuments({}), maxCount);

    if (expectedIndexes) {
        const actualIndexes = coll.getIndexes();
        jsTest.log("*** Checking expectedIndexes " + tojson({actualIndexes, expectedIndexes}));
        for (let expectedIndex of expectedIndexes) {
            let found = 0;
            for (let actualIndex of actualIndexes) {
                if (expectedIndex.name != actualIndex.name) {
                    continue;
                }
                found = true;
                for (let fieldName in expectedIndex) {
                    const actual = getDottedField(actualIndex, fieldName);
                    const expected = expectedIndex[fieldName];
                    assert.eq(bsonUnorderedFieldsCompare(actual, expected), 0, {
                        fieldName,
                        actual,
                        expected,
                    });
                }
            }
            assert(found, {expectedIndex});
        }
    }

    // Validate config.collections doc.
    const ns =
        dbName +
        "." +
        (listCollectionsDoc.type == "timeseries"
            ? getTimeseriesCollForDDLOps(db, collName)
            : collName);
    const collDoc = conn.getCollection("config.collections").findOne({_id: ns});
    if (expectNoShardingMetadata) {
        assert.eq(collDoc, null);
    } else {
        assert.eq(collDoc._id, ns, collDoc);
        if (shardKey) {
            assert(!collDoc.hasOwnProperty("unsplittable"), collDoc);
            assert.eq(collDoc.key, shardKey, collDoc);
        } else {
            assert.eq(collDoc.unsplittable, true, collDoc);
        }
    }
}

/*
 * For each test case in 'testCases', do the following:
 * 1. Create the test collection and insert documents into it.
 * 2. Run the moveCollection command against the collection and validate its sharding metadata and
 *    collection options.
 * 3. Run the shardCollection command and then reshardCollection command against the collection and
 *    validate its sharding metadata and collection options.
 */
function runTest(testCases, configShard) {
    const st = new ShardingTest({shards: 2, configShard});
    testCases.forEach((testCase) => {
        if (testCase.shouldSkip && testCase.shouldSkip(st.s)) {
            return;
        }

        jsTest.log("Running test " + tojsononeline({testCase: testCase.name, configShard}));
        const dbName = "testDb-" + testCase.name;
        const collName = "testColl";
        assert.commandWorked(
            st.s.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
        );
        const ns = testCase.createCollection(st.s, dbName, collName);
        testCase.insertDocuments(st.s, dbName, collName);

        jsTest.log("Test moveCollection " + tojsononeline({testCase: testCase.name, configShard}));
        const moveRes = st.s.adminCommand({moveCollection: ns, toShard: st.shard1.shardName});
        if (testCase.expectedMoveCollectionError) {
            assert.commandFailedWithCode(moveRes, testCase.expectedMoveCollectionError);
        } else {
            assert.commandWorked(moveRes);
        }
        testCase.validateCollection(st.s, dbName, collName, null /* shardKey */);

        jsTest.log(
            "Test reshardCollection " + tojsononeline({testCase: testCase.name, configShard}),
        );
        const coll = st.s.getDB(dbName).getCollection(collName);
        assert.commandWorked(coll.createIndex(shardKey0));
        const shardRes = st.s.adminCommand({shardCollection: ns, key: shardKey0});
        if (testCase.expectedShardCollectionError) {
            assert.commandFailedWithCode(shardRes, testCase.expectedShardCollectionError);
        } else {
            assert.commandWorked(shardRes);
            const reshardRes = st.s.adminCommand({
                reshardCollection: ns,
                key: shardKey1,
                numInitialChunks: 1,
            });
            assert.commandWorked(reshardRes);
        }
        testCase.validateCollection(
            st.s,
            dbName,
            collName,
            testCase.expectedShardCollectionError ? null : shardKey1,
        );
    });
    st.stop();
}

/*
 * Runs 'testCases' on a cluster with a dedicated config server and on one with a config shard.
 */
export function runTestCases(testCases) {
    runTest(testCases, false /* configShard */);
    runTest(testCases, true /* configShard */);
}
