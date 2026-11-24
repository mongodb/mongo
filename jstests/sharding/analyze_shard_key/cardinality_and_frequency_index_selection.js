/**
 * Tests that the cardinality and frequency metrics calculation within the analyzeShardKey command
 * prioritizes indexes that allows it to infer if the shard key is unique.
 *
 * @tags: [
 *   # Requires all nodes to be running the latest binary.
 *   multiversion_incompatible,
 *   requires_fcv_70,
 * ]
 */
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {extractUUIDFromObject} from "jstests/libs/uuid_util.js";
import {AnalyzeShardKeyUtil} from "jstests/sharding/analyze_shard_key/libs/analyze_shard_key_util.js";

const numNodesPerRS = 2;
const numMostCommonValues = 5;

// The write concern to use when inserting documents into test collections. Waiting for the
// documents to get replicated to all nodes is necessary since mongos runs the analyzeShardKey
// command with readPreference "secondaryPreferred".
const writeConcern = {
    w: numNodesPerRS,
};

function testAnalyzeShardKey(conn, {docs, indexSpecs, shardKeys, metrics, collectionOptions}) {
    assert(
        !(collectionOptions && indexSpecs),
        "Cannot specify both collectionOptions and indexSpecs",
    );

    const dbName = "testDb-" + extractUUIDFromObject(UUID());
    const collName = "testColl";
    const ns = dbName + "." + collName;
    jsTest.log(`Testing ${tojson({dbName, collName, docs, indexSpecs, shardKeys, metrics})}`);

    const db = conn.getDB(dbName);
    const coll = db.getCollection(collName);

    if (collectionOptions) {
        assert.commandWorked(db.createCollection(collName, collectionOptions));
    } else {
        assert.commandWorked(db.runCommand({createIndexes: collName, indexes: indexSpecs}));
    }
    assert.commandWorked(coll.insert(docs, {writeConcern}));
    FixtureHelpers.awaitReplication(db);

    for (let shardKey of shardKeys) {
        const res = assert.commandWorked(
            conn.adminCommand({
                analyzeShardKey: ns,
                key: shardKey,
                // Skip calculating the read and write distribution metrics since they are not needed by
                // this test.
                readWriteDistribution: false,
            }),
        );
        AnalyzeShardKeyUtil.assertKeyCharacteristicsMetrics(res.keyCharacteristics, metrics);
    }
}

function testAnalyzeShardKeyFails(
    conn,
    {docs, indexSpecs, shardKey, expectedErrorCode, expectedErrorMsg},
) {
    const dbName = "testDb-" + extractUUIDFromObject(UUID());
    const collName = "testColl";
    const ns = dbName + "." + collName;
    jsTest.log(
        `Testing ${tojson({dbName, collName, docs, indexSpecs, shardKey, expectedErrorCode})}`,
    );

    const db = conn.getDB(dbName);
    const coll = db.getCollection(collName);

    assert.commandWorked(db.runCommand({createIndexes: collName, indexes: indexSpecs}));
    assert.commandWorked(coll.insert(docs, {writeConcern}));
    FixtureHelpers.awaitReplication(db);

    const res = assert.commandFailedWithCode(
        conn.adminCommand({
            analyzeShardKey: ns,
            key: shardKey,
            // Skip calculating the read and write distribution metrics since they are not needed by
            // this test.
            readWriteDistribution: false,
        }),
        expectedErrorCode,
    );
    if (expectedErrorMsg) {
        assert.eq(res.errmsg, expectedErrorMsg, "Unexpected error message", {res});
    }

    assert(coll.drop());
}

function runTest(conn) {
    testAnalyzeShardKey(conn, {
        docs: [{x: -1}, {x: 1}],
        indexSpecs: [
            {
                name: "x_hashed",
                key: {x: "hashed"},
            },
            {
                name: "x_1",
                key: {x: 1},
                unique: true,
            },
        ],
        shardKeys: [{x: 1}, {x: "hashed"}],
        metrics: {
            numDocs: 2,
            isUnique: true,
            numDistinctValues: 2,
            mostCommonValues: [
                {value: {x: -1}, frequency: 1},
                {value: {x: 1}, frequency: 1},
            ],
            numMostCommonValues,
        },
    });

    testAnalyzeShardKey(conn, {
        docs: [{x: -1}, {x: 1}],
        indexSpecs: [
            {
                name: "x_1_not_unique",
                key: {x: 1},
            },
            {
                name: "x_1_unique",
                key: {x: 1},
                unique: true,
            },
        ],
        shardKeys: [{x: 1}, {x: "hashed"}],
        metrics: {
            numDocs: 2,
            isUnique: true,
            numDistinctValues: 2,
            mostCommonValues: [
                {value: {x: -1}, frequency: 1},
                {value: {x: 1}, frequency: 1},
            ],
            numMostCommonValues,
        },
    });

    testAnalyzeShardKey(conn, {
        docs: [{x: -1}, {x: 1}],
        indexSpecs: [
            {
                name: "x_1",
                key: {x: 1},
            },
            {
                name: "x_1_unique_ci",
                key: {x: 1},
                unique: true,
                collation: {locale: "en", strength: 2},
            },
            {
                name: "x_1_unique_hidden",
                key: {x: 1},
                unique: true,
                hidden: true,
            },
        ],
        shardKeys: [{x: 1}, {x: "hashed"}],
        metrics: {
            numDocs: 2,
            isUnique: false,
            numDistinctValues: 2,
            mostCommonValues: [
                {value: {x: -1}, frequency: 1},
                {value: {x: 1}, frequency: 1},
            ],
            numMostCommonValues,
        },
    });

    testAnalyzeShardKey(conn, {
        docs: [
            {x: -1, y: -1},
            {x: 1, y: 1},
        ],
        indexSpecs: [
            {
                name: "x_1_y_1",
                key: {x: 1, y: 1},
            },
            {
                name: "x_1_y_1_unique",
                key: {x: 1, y: 1},
                unique: true,
            },
        ],
        shardKeys: [{x: 1}, {x: "hashed"}],
        metrics: {
            numDocs: 2,
            isUnique: false,
            numDistinctValues: 2,
            mostCommonValues: [
                {value: {x: -1}, frequency: 1},
                {value: {x: 1}, frequency: 1},
            ],
            numMostCommonValues,
        },
    });

    testAnalyzeShardKey(conn, {
        docs: [
            {x: -1, y: -1},
            {x: 1, y: 1},
        ],
        indexSpecs: [
            {
                name: "x_1_y_1",
                key: {x: 1, y: 1},
                unique: true,
            },
            {
                name: "x_1",
                key: {x: 1},
            },
        ],
        shardKeys: [{x: 1}, {x: "hashed"}],
        metrics: {
            numDocs: 2,
            isUnique: false,
            numDistinctValues: 2,
            mostCommonValues: [
                {value: {x: -1}, frequency: 1},
                {value: {x: 1}, frequency: 1},
            ],
            numMostCommonValues,
        },
    });

    testAnalyzeShardKey(conn, {
        docs: [
            {x: -1, y: -1, z: -1},
            {x: 1, y: 1, z: 1},
        ],
        indexSpecs: [
            {
                name: "x_1_y_1_z_1",
                key: {x: 1, y: 1, z: 1},
                unique: true,
            },
            {
                name: "x_1_y_1",
                key: {x: 1, y: 1},
                unique: true,
            },
        ],
        shardKeys: [
            {x: 1, y: 1},
            {x: "hashed", y: 1},
        ],
        metrics: {
            numDocs: 2,
            isUnique: true,
            numDistinctValues: 2,
            mostCommonValues: [
                {value: {x: -1, y: -1}, frequency: 1},
                {value: {x: 1, y: 1}, frequency: 1},
            ],
            numMostCommonValues,
        },
    });

    testAnalyzeShardKey(conn, {
        docs: [
            {x: -1, y: -1},
            {x: 1, y: 1},
        ],
        indexSpecs: [{name: "x_1_y_-1", key: {x: 1, y: -1}}],
        shardKeys: [{x: 1}, {x: "hashed"}],
        metrics: {
            numDocs: 2,
            isUnique: false,
            numDistinctValues: 2,
            mostCommonValues: [
                {value: {x: -1}, frequency: 1},
                {value: {x: 1}, frequency: 1},
            ],
            numMostCommonValues,
        },
    });

    testAnalyzeShardKeyFails(conn, {
        docs: [{x: -1}, {x: 1}],
        indexSpecs: [{name: "x_-1", key: {x: -1}}],
        shardKey: {x: 1},
        expectedErrorCode: ErrorCodes.IllegalOperation,
        expectedErrorMsg:
            "Cannot analyze the characteristics of a shard key that does not have a supporting index",
    });

    testAnalyzeShardKeyFails(conn, {
        docs: [{x: -1}, {x: 1}],
        indexSpecs: [{name: "x_-1", key: {x: -1}, unique: true}],
        shardKey: {x: 1},
        expectedErrorCode: ErrorCodes.IllegalOperation,
        expectedErrorMsg:
            "Cannot analyze the characteristics of a shard key that does not have a supporting index",
    });

    testAnalyzeShardKey(conn, {
        docs: [{_id: -1}, {_id: 1}],
        collectionOptions: {clusteredIndex: {key: {_id: 1}, unique: true}},
        shardKeys: [{_id: 1}],
        metrics: {
            numDocs: 2,
            isUnique: true,
            numDistinctValues: 2,
            mostCommonValues: [
                {value: {_id: -1}, frequency: 1},
                {value: {_id: 1}, frequency: 1},
            ],
            numMostCommonValues,
        },
    });
}

const setParameterOpts = {
    analyzeShardKeyNumMostCommonValues: numMostCommonValues,
};

{
    const st = new ShardingTest({
        shards: 1,
        rs: {nodes: numNodesPerRS, setParameter: setParameterOpts},
    });

    runTest(st.s);

    st.stop();
}

if (!jsTestOptions().useAutoBootstrapProcedure) {
    // TODO: SERVER-80318 Remove block
    const rst = new ReplSetTest({
        nodes: numNodesPerRS,
        nodeOptions: {setParameter: setParameterOpts},
    });
    rst.startSet();
    rst.initiate();
    const primary = rst.getPrimary();

    runTest(primary);

    rst.stopSet();
}
