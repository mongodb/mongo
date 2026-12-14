/*
 * Tests to validate the correct behaviour of checkMetadataConsistency command.
 *
 * @tags: [
 *    requires_fcv_70,
 * ]
 */

import {
    areViewlessTimeseriesEnabled,
    getTimeseriesBucketsColl,
} from "jstests/core/timeseries/libs/viewless_timeseries_util.js";
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {findChunksUtil} from "jstests/sharding/libs/find_chunks_util.js";
import {getTimeseriesCollForDDLOps} from "jstests/core/timeseries/libs/viewless_timeseries_util.js";
import {checkLog} from "src/mongo/shell/check_log.js";

const st = new ShardingTest({});
const mongos = st.s;
const isAuthoritativeShardsCRUDEnabled = FeatureFlagUtil.isPresentAndEnabled(
    mongos,
    "AuthoritativeShardsCRUD",
);

// Use retryWrites when writing to the configsvr because mongos does not automatically retry those.
const mongosSession = mongos.startSession({retryWrites: true});
const configDB = mongosSession.getDatabase("config");

const dbName = "testCheckMetadataConsistencyDB";
let dbCounter = 0;

function checkMetadataConsistency(dbOrColl, options) {
    if (!options || !options.hasOwnProperty("_checkSecondariesMode")) {
        options = {...(options || {}), _checkSecondariesMode: "noSecondaryCheck"};
    }
    return dbOrColl.checkMetadataConsistency(options).toArray();
}

function getNewDb() {
    return mongos.getDB(dbName + dbCounter++);
}

function assertNoInconsistencies(doStrictChunkChecks = true) {
    const checkOptions = {
        "checkIndexes": 1,
        performStrictChunkChecksIfBelowThreshold: doStrictChunkChecks ? 123456789 : 0,
    };

    let res = checkMetadataConsistency(mongos.getDB("admin"), checkOptions);
    assert.eq(
        0,
        res.length,
        "Found unexpected metadata inconsistencies at cluster level: " + tojson(res),
    );

    mongos.getDBNames().forEach((dbName) => {
        if (dbName == "admin") {
            return;
        }

        let db = mongos.getDB(dbName);
        res = checkMetadataConsistency(db, checkOptions);
        assert.eq(
            0,
            res.length,
            "Found unexpected metadata inconsistencies at database level: " + tojson(res),
        );

        db.getCollectionNames().forEach((collName) => {
            let coll = db.getCollection(collName);
            res = checkMetadataConsistency(coll, checkOptions);
            assert.eq(
                0,
                res.length,
                "Found unexpected metadata inconsistencies at collection level: " + tojson(res),
            );
        });
    });
}

// Checks that all properties from the expected object match those in the actual object.
// However, we allow the actual object to have additional properties.
// This is used to ignore extra fields from passthrough suites (e.g. clustered indices).
function matchingPropertiesEqual(expected, actual) {
    return Object.keys(expected).every((key) => bsonWoCompare(actual[key], expected[key]) === 0);
}

function assertCollectionOptionsMismatch(inconsistencies, expectedOptionsWithShards) {
    assert(
        inconsistencies.some((object) => {
            return (
                object.type === "CollectionOptionsMismatch" &&
                expectedOptionsWithShards.length === object.details.options.length &&
                expectedOptionsWithShards.every((expectedO) =>
                    object.details.options.some((o) => {
                        return (
                            bsonWoCompare(o.shards, expectedO.shards) === 0 &&
                            matchingPropertiesEqual(expectedO.options, o.options)
                        );
                    }),
                )
            );
        }),
        "Expected CollectionOptionsMismatch options: " +
            tojson(expectedOptionsWithShards) +
            ", but got " +
            tojson(inconsistencies),
    );
}

// Asserts every entry in `inconsistencies` has a type from `allowedTypes`.
// Used to validate inconsistency lists by content rather than by exact count.
function assertOnlyExpectedInconsistencyTypes(inconsistencies, allowedTypes) {
    const allowed = new Set(allowedTypes);
    inconsistencies.forEach((inc) => {
        assert(
            allowed.has(inc.type),
            "Unexpected inconsistency type " + inc.type + " in " + tojson(inconsistencies),
        );
    });
}

function assertCollectionAuxiliaryMetadataMismatch(inconsistencies, expectedMetadataWithShards) {
    assert(
        inconsistencies.some((object) => {
            return (
                object.type === "CollectionAuxiliaryMetadataMismatch" &&
                expectedMetadataWithShards.length === object.details.collectionMetadata.length &&
                expectedMetadataWithShards.every((expectedO) =>
                    object.details.collectionMetadata.some((o) => {
                        return (
                            bsonWoCompare(o.shards, expectedO.shards) === 0 &&
                            matchingPropertiesEqual(expectedO.md, o.md)
                        );
                    }),
                )
            );
        }),
        "Expected CollectionAuxiliaryMetadataMismatch metadata: " +
            tojson(expectedMetadataWithShards) +
            ", but got " +
            tojson(inconsistencies),
    );
}

function isFcvGraterOrEqualTo(fcvRequired) {
    // Requires all primary shard nodes to be running the fcvRequired version.
    let isFcvGreater = true;
    st.forEachConnection(function (conn) {
        const fcvDoc = conn.adminCommand({getParameter: 1, featureCompatibilityVersion: 1});
        if (
            MongoRunner.compareBinVersions(
                fcvDoc.featureCompatibilityVersion.version,
                fcvRequired,
            ) < 0
        ) {
            isFcvGreater = false;
        }
    });
    return isFcvGreater;
}

// Returns the durable shard catalog chunks collection (config.shard.catalog.chunks) on the given
// shard's replica set primary. Direct edits to this collection desync the shard catalog from the
// global catalog without touching config.chunks, so the config-server routing-table checks stay
// clean.
function durableShardCatalogChunks(rs) {
    return rs.getPrimary().getDB("config").getCollection("shard.catalog.chunks");
}

(function testCursor() {
    jsTest.log("Executing testCursor");
    const db = getNewDb();

    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
    );

    assert.commandWorked(st.shard1.getDB(db.getName()).coll1.insert({_id: "foo"}));
    assert.commandWorked(st.shard1.getDB(db.getName()).coll2.insert({_id: "foo"}));
    assert.commandWorked(st.shard1.getDB(db.getName()).coll3.insert({_id: "foo"}));
    assert.commandWorked(st.shard1.getDB(db.getName()).coll4.insert({_id: "foo"}));

    assert.commandWorked(
        st.s.adminCommand({shardCollection: db.coll1.getFullName(), key: {_id: 1}}),
    );
    assert.commandWorked(
        st.s.adminCommand({shardCollection: db.coll2.getFullName(), key: {_id: 1}}),
    );
    assert.commandWorked(
        st.s.adminCommand({shardCollection: db.coll3.getFullName(), key: {_id: 1}}),
    );
    assert.commandWorked(
        st.s.adminCommand({shardCollection: db.coll4.getFullName(), key: {_id: 1}}),
    );

    // Check correct behaviour of cursor with DBCommandCursor
    let res = db.runCommand({
        checkMetadataConsistency: 1,
        _checkSecondariesMode: "noSecondaryCheck",
        cursor: {batchSize: 1},
    });
    assert.commandWorked(res);

    assert.eq(1, res.cursor.firstBatch.length);
    const cursor = new DBCommandCursor(db, res);
    for (let i = 0; i < 4; i++) {
        assert(cursor.hasNext());
        const inconsistency = cursor.next();
        assert.eq(inconsistency.type, "CollectionUUIDMismatch");
    }
    assert(!cursor.hasNext());

    // Check correct behaviour of cursor with GetMore
    res = db.runCommand({
        checkMetadataConsistency: 1,
        _checkSecondariesMode: "noSecondaryCheck",
        cursor: {batchSize: 3},
    });
    assert.commandWorked(res);
    assert.eq(3, res.cursor.firstBatch.length);

    const getMoreCollName = res.cursor.ns.substr(res.cursor.ns.indexOf(".") + 1);
    res = assert.commandWorked(
        db.runCommand({getMore: res.cursor.id, collection: getMoreCollName}),
    );
    assert.eq(1, res.cursor.nextBatch.length);

    // Clean up the database to pass the hooks that detect inconsistencies
    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testCollectionUUIDMismatchInconsistency() {
    jsTest.log("Executing testCollectionUUIDMismatchInconsistency");
    const db = getNewDb();

    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
    );

    assert.commandWorked(st.shard1.getDB(db.getName()).coll.insert({_id: "foo"}));

    assert.commandWorked(
        st.s.adminCommand({shardCollection: db.coll.getFullName(), key: {_id: 1}}),
    );

    // Database level mode command
    let inconsistencies = checkMetadataConsistency(db);
    assert.eq(1, inconsistencies.length, tojson(inconsistencies));
    assert.eq("CollectionUUIDMismatch", inconsistencies[0].type, tojson(inconsistencies[0]));
    assert.eq(1, inconsistencies[0].details.numDocs, tojson(inconsistencies[0]));

    // Collection level mode command
    const collInconsistencies = checkMetadataConsistency(db.coll);
    assert.eq(1, collInconsistencies.length);
    assert.eq(
        "CollectionUUIDMismatch",
        collInconsistencies[0].type,
        tojson(collInconsistencies[0]),
    );
    assert.eq(1, collInconsistencies[0].details.numDocs, tojson(inconsistencies[0]));

    // Clean up the database to pass the hooks that detect inconsistencies
    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testMisplacedCollection() {
    jsTest.log("Executing testMisplacedCollection");
    const db = getNewDb();

    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
    );

    assert.commandWorked(st.shard1.getDB(db.getName()).coll.insert({_id: "foo"}));

    // Database level mode command
    let inconsistencies = checkMetadataConsistency(db);
    assert.eq(1, inconsistencies.length, tojson(inconsistencies));
    assert.eq("MisplacedCollection", inconsistencies[0].type, tojson(inconsistencies[0]));
    assert.eq(1, inconsistencies[0].details.numDocs, tojson(inconsistencies[0]));

    // Collection level mode command
    const collInconsistencies = checkMetadataConsistency(db.coll);
    assert.eq(1, collInconsistencies.length, tojson(inconsistencies));
    assert.eq("MisplacedCollection", collInconsistencies[0].type, tojson(inconsistencies[0]));
    assert.eq(1, collInconsistencies[0].details.numDocs, tojson(inconsistencies[0]));

    // Clean up the database to pass the hooks that detect inconsistencies
    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testMisplacedCollectionOnConfigServer() {
    jsTest.log("Executing testMisplacedCollectionOnConfigServer");

    const db = getNewDb();
    assert.commandWorked(mongos.adminCommand({enableSharding: db.getName()}));

    assert.commandWorked(st.configRS.getPrimary().getDB(db.getName()).coll.insert({_id: "foo"}));

    // Database level mode command
    let inconsistencies = checkMetadataConsistency(db);
    assert.eq(1, inconsistencies.length, tojson(inconsistencies));
    assert.eq("MisplacedCollection", inconsistencies[0].type, tojson(inconsistencies[0]));
    assert.eq(1, inconsistencies[0].details.numDocs, tojson(inconsistencies[0]));

    // Collection level mode command
    const collInconsistencies = checkMetadataConsistency(db.coll);
    assert.eq(1, collInconsistencies.length, tojson(inconsistencies));
    assert.eq("MisplacedCollection", collInconsistencies[0].type, tojson(inconsistencies[0]));
    assert.eq(1, collInconsistencies[0].details.numDocs, tojson(inconsistencies[0]));

    // Clean up the database to pass the hooks that detect inconsistencies
    db.dropDatabase();
    assert.commandWorked(
        st.configRS.getPrimary().getDB(db.getName()).runCommand({dropDatabase: 1}),
    );
    assertNoInconsistencies();
})();

(function testMissingShardKeyInconsistency() {
    jsTest.log("Executing testMissingShardKeyInconsistency");

    const db = getNewDb();
    const kSourceCollName = "coll";

    st.shardColl(
        kSourceCollName,
        {skey: 1},
        {skey: 0},
        {skey: 1},
        db.getName(),
        true /* waitForDelete */,
    );

    // Connect directly to shards to bypass the mongos checks for dropping shard key indexes
    assert.commandWorked(st.shard0.getDB(db.getName()).coll.dropIndex({skey: 1}));
    assert.commandWorked(st.shard1.getDB(db.getName()).coll.dropIndex({skey: 1}));

    assert.commandWorked(st.s.getDB(db.getName()).coll.insert({skey: -10}));
    assert.commandWorked(st.s.getDB(db.getName()).coll.insert({skey: 10}));

    // Database level mode command
    let inconsistencies = checkMetadataConsistency(db);
    assert.eq(2, inconsistencies.length, tojson(inconsistencies));
    assert.eq("MissingShardKeyIndex", inconsistencies[0].type, tojson(inconsistencies[0]));
    assert.eq("MissingShardKeyIndex", inconsistencies[1].type, tojson(inconsistencies[1]));

    // Clean up the database to pass the hooks that detect inconsistencies
    db.dropDatabase();
    assertNoInconsistencies();
})();

if (FeatureFlagUtil.isPresentAndEnabled(st.s, "CheckRangeDeletionsWithMissingShardKeyIndex")) {
    (function testRangeDeletionWithMissingRangedShardKeyInconsistency() {
        jsTest.log("Executing testRangeDeletionWithMissingRangedShardKeyInconsistency");
        // Check inconsistencies in case one shard does not own a chunk but has an outstanding range
        // deletion, and one shard own two chunks with no outstanding range deletions

        const db = getNewDb();
        const dbName = db.getName();
        const kSourceCollName = "coll";
        const ns = dbName + "." + kSourceCollName;

        // Enable the range deletion indexes checks
        const checkOptions = {"checkRangeDeletionIndexes": 1};

        // Enforce dbPrimary to be shard0 (first chunk is on shard0 is granted)
        assert.commandWorked(
            st.s.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
        );

        st.shardColl(
            kSourceCollName,
            {skey: 1},
            {skey: 0},
            {skey: 1},
            dbName,
            true /* waitForDelete */,
        );

        // Suspend range deletions
        let suspendRangeDeletionShard0 = configureFailPoint(st.shard0, "suspendRangeDeletion");

        // Move one chunk to create an orphaned range on shard0 (donor)
        assert.commandWorked(
            st.s.adminCommand({moveChunk: ns, find: {skey: -10}, to: st.shard1.shardName}),
        );

        // Connect directly to shards to bypass the mongos checks for dropping shard key indexes
        assert.commandWorked(st.shard0.getDB(dbName).coll.dropIndex({skey: 1}));
        assert.commandWorked(st.shard1.getDB(dbName).coll.dropIndex({skey: 1}));
        assert.commandWorked(st.s.getDB(dbName).coll.insert({skey: -10}));
        assert.commandWorked(st.s.getDB(dbName).coll.insert({skey: 10}));

        // Check inconsistencies
        let inconsistencies = checkMetadataConsistency(db, checkOptions);
        assert.eq(2, inconsistencies.length, tojson(inconsistencies));
        const incTypes = inconsistencies.map((inconsistency) => inconsistency.type);
        const correctIncTypes =
            incTypes.includes("MissingShardKeyIndex") &&
            incTypes.includes("RangeDeletionMissingShardKeyIndex");
        assert.eq(true, correctIncTypes, tojson(inconsistencies));

        // Clean up the database to pass the hooks that detect inconsistencies
        db.dropDatabase();
        assertNoInconsistencies();

        // Turn off fail point
        suspendRangeDeletionShard0.off();
    })();

    (function testRangeDeletionWithMissingHashedShardKeyInconsistency() {
        jsTest.log("Executing testRangeDeletionWithMissingHashedShardKeyInconsistency");

        const db = getNewDb();
        const dbName = db.getName();
        const kSourceCollName = "coll";
        const ns = dbName + "." + kSourceCollName;

        // Enable the range deletion indexes checks
        const checkOptions = {"checkRangeDeletionIndexes": 1};

        st.shardColl(kSourceCollName, {skey: "hashed"}, false, false, dbName, false);

        // Insert some documents into the collection
        const numDocs = 100;
        let bulk = db.getCollection(kSourceCollName).initializeUnorderedBulkOp();
        for (let i = 0; i < numDocs; i++) {
            bulk.insert({skey: i});
        }
        assert.commandWorked(bulk.execute());

        // Check inconsistencies in case one shard owns a chunk and has a outstanding range
        // deletion, and one shard owns two chunks and has no outstanding range deletions
        let suspendRangeDeletionShard0 = configureFailPoint(st.shard0, "suspendRangeDeletion");
        let chunk0 = findChunksUtil.findOneChunkByNs(st.s.getDB("config"), ns, {
            shard: st.shard0.shardName,
        });
        assert.commandWorked(db.adminCommand({split: ns, bounds: [chunk0.min, chunk0.max]}));
        let halfChunk = findChunksUtil.findOneChunkByNs(st.s.getDB("config"), ns, {
            shard: st.shard0.shardName,
        });
        assert.commandWorked(
            db.adminCommand({
                moveChunk: ns,
                bounds: [halfChunk.min, halfChunk.max],
                to: st.shard1.shardName,
            }),
        );
        assert.commandWorked(st.shard0.getDB(dbName).coll.dropIndex({skey: "hashed"}));

        let inc0 = checkMetadataConsistency(db, checkOptions);
        assert.eq(1, inc0.length, tojson(inc0));
        assert.eq("RangeDeletionMissingShardKeyIndex", inc0[0].type, tojson(inc0[0]));

        // Check inconsistencies in case one shard does not own chunks and has outstanding range
        // deletions, and one shard owns two chunks and has no outstanding range deletions
        assert.commandWorked(st.shard0.getDB(dbName).coll.createIndex({skey: "hashed"}));
        halfChunk = findChunksUtil.findOneChunkByNs(st.s.getDB("config"), ns, {
            shard: st.shard0.shardName,
        });
        assert.commandWorked(
            db.adminCommand({
                moveChunk: ns,
                bounds: [halfChunk.min, halfChunk.max],
                to: st.shard1.shardName,
            }),
        );
        assert.commandWorked(st.shard0.getDB(dbName).coll.dropIndex({skey: "hashed"}));

        let inc1 = checkMetadataConsistency(db, checkOptions);
        assert.eq(1, inc1.length, tojson(inc1));
        assert.eq("RangeDeletionMissingShardKeyIndex", inc1[0].type, tojson(inc1[0]));

        // Clean up the database to pass the hooks that detect inconsistencies
        db.dropDatabase();
        assertNoInconsistencies();

        // Turn off fail point
        suspendRangeDeletionShard0.off();
    })();
}

(function testMissingIndex() {
    jsTest.log("Executing testMissingIndex");

    const db = getNewDb();
    const coll = db.coll;
    const shard0Coll = st.shard0.getDB(db.getName()).coll;
    const shard1Coll = st.shard1.getDB(db.getName()).coll;
    st.shardColl(coll, {skey: 1});

    const checkOptions = {"checkIndexes": 1};

    // Check missing index on one shard
    assert.commandWorked(coll.createIndex({key1: 1}, "index1"));
    assert.commandWorked(shard1Coll.dropIndex("index1"));

    let inconsistencies = checkMetadataConsistency(db, checkOptions);
    assert.eq(1, inconsistencies.length, tojson(inconsistencies));
    assert.eq("InconsistentIndex", inconsistencies[0].type, tojson(inconsistencies));
    let collInconsistencies = checkMetadataConsistency(coll, checkOptions);
    assert.eq(sortDoc(inconsistencies), sortDoc(collInconsistencies));

    // Fix inconsistencies and assert none are left
    assert.commandWorked(shard0Coll.dropIndex("index1"));
    assertNoInconsistencies();

    // Check inconsistent index property across shards
    assert.commandWorked(
        shard0Coll.createIndex({key1: 1}, {name: "index1", sparse: true, expireAfterSeconds: 3600}),
    );
    assert.commandWorked(shard1Coll.createIndex({key1: 1}, {name: "index1", sparse: true}));

    inconsistencies = checkMetadataConsistency(db, checkOptions);
    assert.eq(1, inconsistencies.length, tojson(inconsistencies));
    assert.eq("InconsistentIndex", inconsistencies[0].type, tojson(inconsistencies));
    collInconsistencies = checkMetadataConsistency(coll, checkOptions);
    assert.eq(sortDoc(inconsistencies), sortDoc(collInconsistencies));

    // Fix inconsistencies and assert none are left
    assert.commandWorked(shard0Coll.dropIndex("index1"));
    assert.commandWorked(shard1Coll.dropIndex("index1"));
    assertNoInconsistencies();

    db.dropDatabase();
})();

(function testHiddenShardedCollections() {
    jsTest.log("Executing testHiddenShardedCollections");

    const kSourceCollName = "coll";
    const db1 = getNewDb();
    const coll1 = db1[kSourceCollName];
    const db2 = getNewDb();
    const coll2 = db2[kSourceCollName];

    // Create two sharded collections in two different databases
    st.shardColl(coll1, {skey: 1});
    st.shardColl(coll2, {skey: 1});

    // Save db1 and db2 configuration to restore it later
    const configDatabasesColl = mongos.getDB("config").databases;
    const db1ConfigEntry = configDatabasesColl.findOne({_id: db1.getName()});
    const db2ConfigEntry = configDatabasesColl.findOne({_id: db2.getName()});

    // Check that there are no inconsistencies so far
    assertNoInconsistencies();

    // Remove db1 so that coll1 became hidden
    assert.commandWorked(configDatabasesColl.deleteOne({_id: db1.getName()}));

    let inconsistencies = checkMetadataConsistency(mongos.getDB("admin"));
    assert.eq(1, inconsistencies.length, tojson(inconsistencies));
    assert.eq("HiddenShardedCollection", inconsistencies[0].type, tojson(inconsistencies[0]));
    assert.eq(
        coll1.getFullName(),
        inconsistencies[0].details.namespace,
        tojson(inconsistencies[0]),
    );

    // Remove db2 so that coll2 also became hidden
    assert.commandWorked(configDatabasesColl.deleteOne({_id: db2.getName()}));

    inconsistencies = checkMetadataConsistency(mongos.getDB("admin"));
    assert.eq(2, inconsistencies.length, tojson(inconsistencies));
    assert.eq("HiddenShardedCollection", inconsistencies[0].type, tojson(inconsistencies[0]));
    assert.eq(
        coll1.getFullName(),
        inconsistencies[0].details.namespace,
        tojson(inconsistencies[0]),
    );
    assert.eq("HiddenShardedCollection", inconsistencies[1].type, tojson(inconsistencies[1]));
    assert.eq(
        coll2.getFullName(),
        inconsistencies[1].details.namespace,
        tojson(inconsistencies[1]),
    );

    // Restore db1 and db2 configuration to ensure the correct behavior of dropDatabase operations
    assert.commandWorked(configDatabasesColl.insertMany([db1ConfigEntry, db2ConfigEntry]));

    // Clean up the database to pass the hooks that detect inconsistencies
    db1.dropDatabase();
    db2.dropDatabase();
    assertNoInconsistencies();
})();

(function testRoutingTableInconsistency() {
    jsTest.log("Executing testRoutingTableInconsistency");

    const db = getNewDb();
    const kSourceCollName = "coll";
    const ns = db[kSourceCollName].getFullName();

    st.shardColl(db[kSourceCollName], {skey: 1});

    // Insert a RoutingTableRangeOverlap inconsistency
    const collUuid = configDB.collections.findOne({_id: ns}).uuid;
    const chunk = configDB.chunks.findOne({uuid: collUuid});
    assert.commandWorked(configDB.chunks.updateOne({_id: chunk._id}, {$set: {max: {skey: 10}}}));

    // Insert a ZonesRangeOverlap inconsistency
    let entry = {
        _id: {ns: ns, min: {"skey": -100}},
        ns: ns,
        min: {"skey": -100},
        max: {"skey": 100},
        tag: "a",
    };
    assert.commandWorked(configDB.tags.insert(entry));
    entry = {
        _id: {ns: ns, min: {"skey": 50}},
        ns: ns,
        min: {"skey": 50},
        max: {"skey": 150},
        tag: "a",
    };
    assert.commandWorked(configDB.tags.insert(entry));

    // Database level mode command
    let inconsistencies = checkMetadataConsistency(db);
    // TODO (SERVER-98118): Leave a single assert.eq(4, inconsistencies.length) once v9.0 branches out
    assert.between(3, inconsistencies.length, 4, tojson(inconsistencies));
    assert(
        inconsistencies.some((object) => object.type === "RoutingTableRangeOverlap"),
        tojson(inconsistencies),
    );
    assert(
        inconsistencies.some((object) => object.type === "ZonesRangeOverlap"),
        tojson(inconsistencies),
    );
    assert(
        inconsistencies.some(
            (object) => object.type === "InconsistentShardCatalogCollectionMetadata",
        ),
        tojson(inconsistencies),
    );

    // Clean up the database to pass the hooks that detect inconsistencies
    assert.commandWorked(configDB.chunks.updateOne({_id: chunk._id}, {$set: {max: chunk.max}}));
    db.dropDatabase();
    inconsistencies = checkMetadataConsistency(mongos.getDB("admin"));
    assert.eq(0, inconsistencies.length, tojson(inconsistencies));
})();

(function testMissingRoutingTableInconsistency() {
    if (jsTest.options().storageEngine === "inMemory") {
        jsTestLog(
            "Skipping testMissingRoutingTableInconsistency because we need persistance to restart nodes",
        );
        return;
    }

    const db = getNewDb();
    const kSourceCollName = "missing_chunks";
    const ns = db[kSourceCollName].getFullName();

    st.shardColl(db[kSourceCollName], {skey: 1});

    // Insert a MissingRoutingTable inconsistency
    const collUuid = configDB.collections.findOne({_id: ns}).uuid;
    const chunks = configDB.chunks.find({uuid: collUuid}).toArray();
    assert.gt(chunks.length, 0, chunks);
    assert.commandWorked(configDB.chunks.deleteMany({uuid: collUuid}));

    // Restart nodes to clear filtering metadata to trigger a refresh with following operations.
    // We do this so that we also test that, in addition to finding the MissingRoutingTable
    // inconsistency, all inconsistency checks deal with a chunk metadata inconsistency gracefully.
    st.restartShardRS(0);

    // Cluster level mode command
    let inconsistencies = checkMetadataConsistency(mongos.getDB("admin"));
    assert.gte(inconsistencies.length, 2, tojson(inconsistencies));
    assert(
        inconsistencies.some((object) => object.type === "MissingRoutingTable"),
        tojson(inconsistencies),
    );
    assert(
        inconsistencies.some(
            (object) => object.type === "InconsistentShardCatalogCollectionMetadata",
        ),
        tojson(inconsistencies),
    );

    // Clean up the database to pass the hooks that detect inconsistencies
    assert.commandWorked(configDB.chunks.insertMany(chunks));
    db.dropDatabase();
    inconsistencies = checkMetadataConsistency(mongos.getDB("admin"));
    assert.eq(0, inconsistencies.length, tojson(inconsistencies));
})();

(function testClusterLevelMode() {
    jsTest.log("Executing testClusterLevelMode");

    const db_MisplacedCollection1 = getNewDb();
    const db_MisplacedCollection2 = getNewDb();
    const db_CollectionUUIDMismatch = getNewDb();

    // Insert MisplacedCollection inconsistency in db_MisplacedCollection1
    assert.commandWorked(
        mongos.adminCommand({
            enableSharding: db_MisplacedCollection1.getName(),
            primaryShard: st.shard0.shardName,
        }),
    );
    assert.commandWorked(
        st.shard1.getDB(db_MisplacedCollection1.getName()).coll.insert({_id: "foo"}),
    );

    // Insert MisplacedCollection inconsistency in db_MisplacedCollection2
    assert.commandWorked(
        mongos.adminCommand({
            enableSharding: db_MisplacedCollection2.getName(),
            primaryShard: st.shard1.shardName,
        }),
    );
    assert.commandWorked(
        st.shard0.getDB(db_MisplacedCollection2.getName()).coll.insert({_id: "foo"}),
    );

    // Insert CollectionUUIDMismatch inconsistency in db_CollectionUUIDMismatch
    assert.commandWorked(
        mongos.adminCommand({
            enableSharding: db_CollectionUUIDMismatch.getName(),
            primaryShard: st.shard1.shardName,
        }),
    );

    assert.commandWorked(
        st.shard0.getDB(db_CollectionUUIDMismatch.getName()).coll.insert({_id: "foo"}),
    );

    assert.commandWorked(
        st.s.adminCommand({
            shardCollection: db_CollectionUUIDMismatch.coll.getFullName(),
            key: {_id: 1},
        }),
    );

    // Cluster level mode command
    let inconsistencies = checkMetadataConsistency(mongos.getDB("admin"));

    // Check that there are 3 inconsistencies: 2 MisplacedCollection and 1 CollectionUUIDMismatch
    assert.eq(3, inconsistencies.length, tojson(inconsistencies));
    const count = inconsistencies.reduce((acc, object) => {
        return object.type === "MisplacedCollection" ? acc + 1 : acc;
    }, 0);
    assert.eq(2, count, tojson(inconsistencies));
    assert(
        inconsistencies.some((object) => object.type === "CollectionUUIDMismatch"),
        tojson(inconsistencies),
    );

    // Clean up the databases to pass the hooks that detect inconsistencies
    db_MisplacedCollection1.dropDatabase();
    db_MisplacedCollection2.dropDatabase();
    db_CollectionUUIDMismatch.dropDatabase();
    assertNoInconsistencies();
})();

(function testUnsplittableCollectionHas2Chunks() {
    jsTest.log("Executing testUnsplittableCollectionHas2Chunks");

    const db = getNewDb();
    const kSourceCollName = "unsplittable_collection";
    const kNss = db.getName() + "." + kSourceCollName;
    // create a splittable collection with 2 chunks
    assert.commandWorked(db.adminCommand({shardCollection: kNss, key: {_id: 1}}));
    mongos.getCollection(kNss).insert({_id: 0});
    mongos.getCollection(kNss).insert({_id: 2});
    assert.commandWorked(mongos.adminCommand({split: kNss, middle: {_id: 1}}));

    let no_inconsistency = checkMetadataConsistency(db);
    assert.eq(no_inconsistency.length, 0);

    // make the collection unsplittable
    assert.commandWorked(configDB.collections.update({_id: kNss}, {$set: {unsplittable: true}}));

    let inconsistencies_chunks = checkMetadataConsistency(db);

    // Direct edits to the `unsplittable` field on config.collections desync the global catalog
    // from the per-shard catalog: the same divergence is reported once from the in-memory shard
    // catalog and a second time from the durable shard catalog when authoritative shard CRUD is
    // active. Validate by content, not by an exact count that depends on the feature flag set.
    assert.contains(
        "TrackedUnshardedCollectionHasMultipleChunks",
        inconsistencies_chunks.map((x) => x.type),
        tojson(inconsistencies_chunks),
    );
    assertOnlyExpectedInconsistencyTypes(inconsistencies_chunks, [
        "TrackedUnshardedCollectionHasMultipleChunks",
        "InconsistentShardCatalogCollectionMetadata",
    ]);

    // Clean up the database to pass the hooks that detect inconsistencies
    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testUnsplittableHasInvalidKey() {
    jsTest.log("Executing testUnsplittableHasInvalidKey");

    const db = getNewDb();
    const kSourceCollName = "unsplittable_collection";
    const kNss = db.getName() + "." + kSourceCollName;
    const primaryShard = st.shard1;

    // set a primary shard
    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: primaryShard.shardName}),
    );

    // create a splittable collection with a key != {_id:1}
    assert.commandWorked(db.adminCommand({shardCollection: kNss, key: {x: 1}}));

    let no_inconsistency = checkMetadataConsistency(db);
    assert.eq(no_inconsistency.length, 0);

    // make the collection unsplittable and catch the inconsistency
    assert.commandWorked(configDB.collections.update({_id: kNss}, {$set: {unsplittable: true}}));

    let inconsistencies_key = checkMetadataConsistency(db);
    assert.eq(isAuthoritativeShardsCRUDEnabled ? 3 : 2, inconsistencies_key.length);
    assert.contains(
        "TrackedUnshardedCollectionHasInvalidKey",
        inconsistencies_key.map((x) => x.type),
        tojson(inconsistencies_key),
    );
    if (isAuthoritativeShardsCRUDEnabled) {
        assertOnlyExpectedInconsistencyTypes(inconsistencies_key, [
            "TrackedUnshardedCollectionHasInvalidKey",
            "InconsistentShardCatalogCollectionMetadata",
        ]);
    }

    // Clean up the database to pass the hooks that detect inconsistencies
    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testTimeseriesOptionsMismatch() {
    jsTest.log("Executing testTimeseriesOptionsMismatch");

    const db = getNewDb();
    const kSourceCollName = "tracked_collection";
    const kNss = db.getName() + "." + kSourceCollName;
    const primaryShard = st.shard0;

    // Set a primary shard.
    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: primaryShard.shardName}),
    );

    const nonOverlappingDefaults = FeatureFlagUtil.isPresentAndEnabled(
        primaryShard,
        "FixedBucketingDefault",
    );

    assert.commandWorked(
        db.adminCommand({
            shardCollection: kNss,
            key: {time: 1},
            timeseries: {
                timeField: "time",
                metaField: "meta",
                granularity: "minutes",
            },
        }),
    );
    assertNoInconsistencies();

    const localTimeseries = db.getCollectionInfos({name: kSourceCollName})[0].options.timeseries;
    assert.eq(86400, localTimeseries.bucketMaxSpanSeconds);

    if (nonOverlappingDefaults) {
        assert.eq(undefined, localTimeseries.granularity);
        assert.eq(86400, localTimeseries.bucketRoundingSeconds);
    } else {
        assert.eq("minutes", localTimeseries.granularity);
        assert.eq(undefined, localTimeseries.bucketRoundingSeconds);
    }

    // Corrupt the catalog using fields appropriate to the active format.
    const changedOptions = nonOverlappingDefaults
        ? {bucketMaxSpanSeconds: 3600, bucketRoundingSeconds: 3600}
        : {granularity: "seconds"};

    const configTimeseries = Object.assign({}, localTimeseries, changedOptions);

    assert.commandWorked(
        configDB.collections.update(
            {_id: getTimeseriesCollForDDLOps(db, db[kSourceCollName]).getFullName()},
            {
                $set: Object.fromEntries(
                    Object.entries(changedOptions).map(([field, value]) => [
                        `timeseriesFields.${field}`,
                        value,
                    ]),
                ),
            },
        ),
    );

    const inconsistencies = checkMetadataConsistency(db);
    assert.eq(1, inconsistencies.length);
    assertCollectionOptionsMismatch(inconsistencies, [
        {shards: [primaryShard.shardName], options: {timeseriesFields: localTimeseries}},
        {shards: ["config"], options: {timeseriesFields: configTimeseries}},
    ]);

    // Clean up the database to pass the hooks that detect inconsistencies.
    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testCollectionAuxiliaryMetadataMismatch() {
    jsTest.log("Executing testCollectionAuxiliaryMetadataMismatch");

    // TODO SERVER-95414 Remove FCV check when 9.0 becomes last LTS.
    if (!isFcvGraterOrEqualTo("8.1")) {
        jsTestLog(
            "Skipping testCollectionAuxiliaryMetadataMismatch test because required FCV is less than 8.1.",
        );
        return;
    }

    const db = getNewDb();
    const kSourceCollName = "toplevel_metadata_inconsistent";
    const kNss = db.getName() + "." + kSourceCollName;
    const primaryShard = st.shard0;
    const anotherShard = st.shard1;

    // Set a primary shard.
    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: primaryShard.shardName}),
    );

    // Create a tracked collection and place data in 2 shards.
    assert.commandWorked(db.adminCommand({shardCollection: kNss, key: {x: 1}}));
    assert.commandWorked(st.s.adminCommand({split: kNss, middle: {x: 0}}));
    assert.commandWorked(
        st.s.adminCommand({moveChunk: kNss, find: {x: 0}, to: anotherShard.shardName}),
    );
    assertNoInconsistencies();

    // Insert a catalog top level metadata inconsistency and check that it's detected.
    const fpsimulateCatalogTopLevelMetadataInconsistency = configureFailPoint(
        primaryShard,
        "simulateCatalogTopLevelMetadataInconsistency",
    );

    const inconsistencies = checkMetadataConsistency(db);
    assert.eq(1, inconsistencies.length);
    assertCollectionAuxiliaryMetadataMismatch(inconsistencies, [
        {
            shards: [primaryShard.shardName],
            md: {ns: kNss, testOnlyInconsistentField: primaryShard.shardName},
        },
        {
            shards: [anotherShard.shardName],
            md: {ns: kNss, testOnlyInconsistentField: anotherShard.shardName},
        },
    ]);

    fpsimulateCatalogTopLevelMetadataInconsistency.off();

    // Clean up the database to pass the hooks that detect inconsistencies.
    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testUnexpectedAdminDatabaseInGlobalCatalog() {
    jsTest.log("Executing testUnexpectedAdminDatabaseInGlobalCatalog");

    // Register the 'admin' database in the global catalog.
    assert.commandWorked(
        configDB.databases.insertOne({
            _id: "admin",
            primary: "config",
            version: {uuid: UUID(), lastMod: NumberInt(1), timestamp: Timestamp(1, 0)},
        }),
    );

    // Check no inconsistencies are present, but with a successful run of checkMetadataConsistency.
    assertNoInconsistencies();

    // Clean up the inconsistency for following test cases.
    assert.commandWorked(configDB.databases.deleteOne({_id: "admin"}));
})();

(function testDefaultCollationMismatch1() {
    jsTest.log("Executing testDefaultCollationMismatch1");

    const db = getNewDb();
    const kSourceCollName = "tracked_collection";
    const kNss = db.getName() + "." + kSourceCollName;
    const primaryShard = st.shard0;

    // Set a primary shard.
    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: primaryShard.shardName}),
    );

    // Create a collection with a specific default collation.
    assert.commandWorked(db.runCommand({create: kSourceCollName, collation: {locale: "ca"}}));
    const localCollation = db.getCollectionInfos({name: kSourceCollName})[0].options.collation;
    assertNoInconsistencies();

    // Shard the collection to make it tracked.
    // Note: we need to specify a simple collation on shardCollection command to make clear that
    // chunks will be sorted using a simple collation, however, the default collation for the
    // collection is preserved to {'locale':'ca'}.
    assert.commandWorked(
        db.adminCommand({shardCollection: kNss, key: {x: 1}, collation: {locale: "simple"}}),
    );

    const no_inconsistency = checkMetadataConsistency(db);
    assert.eq(0, no_inconsistency.length);

    // Update the default collation on the sharding catalog only and catch the inconsistency.
    assert.commandWorked(
        configDB.collections.update({_id: kNss}, {$unset: {defaultCollation: ""}}),
    );

    const inconsistencies = checkMetadataConsistency(db);
    assert.eq(isAuthoritativeShardsCRUDEnabled ? 3 : 2, inconsistencies.length);
    assertCollectionOptionsMismatch(inconsistencies, [
        {shards: [primaryShard.shardName], options: {defaultCollation: localCollation}},
        {shards: ["config"], options: {defaultCollation: {}}},
    ]);
    if (isAuthoritativeShardsCRUDEnabled) {
        assertOnlyExpectedInconsistencyTypes(inconsistencies, [
            "CollectionOptionsMismatch",
            "InconsistentShardCatalogCollectionMetadata",
        ]);
    }

    // Clean up the database to pass the hooks that detect inconsistencies.
    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testCappedCollectionCantBeSharded() {
    jsTest.log("Executing testCappedCollectionCantBeSharded");

    const db = getNewDb();
    const kSourceCollName = "capped_collection";
    const kNss = db.getName() + "." + kSourceCollName;
    const primaryShard = st.shard0;

    // Set a primary shard.
    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: primaryShard.shardName}),
    );

    // Create a capped collection.
    assert.commandWorked(db.runCommand({create: kSourceCollName, capped: true, size: 1000}));
    assertNoInconsistencies();

    // Register another collection as sharded to be able to get a config.collections document as
    // a reference.
    const kNssSharded = db.getName() + ".sharded_collection";
    assert.commandWorked(db.adminCommand({shardCollection: kNssSharded, key: {_id: 1}}));

    let collEntry = configDB.collections.findOne({_id: kNssSharded});
    const shardedCollUuid = collEntry.uuid;

    // Insert a new collection into config.collections with the nss and uuid from the unsharded
    // capped collection previously created.
    const uuid = db.getCollectionInfos({name: kSourceCollName})[0].info.uuid;
    collEntry._id = kNss;
    collEntry.uuid = uuid;
    configDB.collections.insert(collEntry);

    // Insert a chunk entry for the tracked unsharded collection.
    const chunkEntry = {
        "uuid": uuid,
        "min": {"_id": MinKey},
        "max": {"_id": MaxKey},
        "shard": primaryShard.shardName,
        "lastmod": Timestamp(0, 1),
        "onCurrentShardSince": Timestamp(0, 1),
        "history": [{"validAfter": Timestamp(0, 1), "shard": primaryShard.shardName}],
    };
    configDB.chunks.insert(chunkEntry);

    // Catch the inconsistency.
    const inconsistencies = checkMetadataConsistency(db);
    assert.neq(0, inconsistencies.length);
    assertCollectionOptionsMismatch(inconsistencies, [
        {shards: [primaryShard.shardName], options: {capped: true}},
        {shards: ["config"], options: {capped: false, unsplittable: false}},
    ]);

    // Clean up the database to pass the hooks that detect inconsistencies.
    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testCollectionNotFoundOnAnyShard() {
    jsTest.log("Executing testCollectionNotFoundOnAnyShard");

    const db = getNewDb();
    const kSourceCollName = "collection";
    const kNss = db.getName() + "." + kSourceCollName;
    const primaryShard = st.shard0;
    const anotherShard = st.shard1;

    if (!isFcvGraterOrEqualTo("8.0")) {
        jsTestLog(
            "Skipping testCappedCollectionCantBeSharded test because required FCV is less than 8.0.",
        );
        return;
    }

    // Set a primary shard.
    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: primaryShard.shardName}),
    );

    // Create a tracked collection.
    assert.commandWorked(db.adminCommand({shardCollection: kNss, key: {x: 1}}));
    assert.commandWorked(st.s.adminCommand({split: kNss, middle: {x: 0}}));
    assert.commandWorked(
        st.s.adminCommand({moveChunk: kNss, find: {x: 0}, to: anotherShard.shardName}),
    );
    assertNoInconsistencies();

    // Drop the collection on all the shards and catch the inconsistency
    primaryShard.getDB(db.getName()).runCommand({drop: kSourceCollName});
    anotherShard.getDB(db.getName()).runCommand({drop: kSourceCollName});

    const inconsistencies = checkMetadataConsistency(db);
    assert.gte(inconsistencies.length, 2);
    assert(
        inconsistencies.some(
            (object) =>
                object.type === "MissingLocalCollection" &&
                object.details.shard === primaryShard.shardName,
        ),
        tojson(inconsistencies),
    );
    assert(
        inconsistencies.some(
            (object) =>
                object.type === "MissingLocalCollection" &&
                object.details.shard === anotherShard.shardName,
        ),
        tojson(inconsistencies),
    );

    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testUuidMismatchAcrossShards() {
    jsTest.log("Executing testUuidMismatchAcrossShards");

    const db = getNewDb();
    const kSourceCollName = "collection";
    const kNss = db.getName() + "." + kSourceCollName;
    const primaryShard = st.shard0;
    const anotherShard = st.shard1;

    if (!isFcvGraterOrEqualTo("8.0")) {
        jsTestLog(
            "Skipping testUuidMismatchAcrossShards test because required FCV is less than 8.0. ",
        );
        return;
    }

    // Set a primary shard.
    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: primaryShard.shardName}),
    );

    // Create a tracked collection and place data in 2 shards.
    assert.commandWorked(db.adminCommand({shardCollection: kNss, key: {x: 1}}));
    assert.commandWorked(st.s.adminCommand({split: kNss, middle: {x: 0}}));
    assert.commandWorked(
        st.s.adminCommand({moveChunk: kNss, find: {x: 0}, to: anotherShard.shardName}),
    );
    const uuidOnPrimaryShard = db.getCollectionInfos({name: kSourceCollName})[0].info.uuid;
    assertNoInconsistencies();

    // Create the same nss in a different shard, which means that both collections will differ on
    // the uuid.
    anotherShard.getDB(db.getName()).runCommand({drop: kSourceCollName});
    anotherShard.getDB(db.getName()).runCommand({create: kSourceCollName});
    const uuidOnAnotherShard = anotherShard
        .getDB(db.getName())
        .getCollectionInfos({name: kSourceCollName})[0].info.uuid;

    // Catch the inconsistency.
    const inconsistencies = checkMetadataConsistency(db);
    assert.neq(0, inconsistencies.length);
    assertCollectionOptionsMismatch(inconsistencies, [
        {shards: [primaryShard.shardName], options: {uuid: uuidOnPrimaryShard}},
        {shards: [anotherShard.shardName], options: {uuid: uuidOnAnotherShard}},
    ]);

    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testDbPrimaryWithoutData() {
    jsTest.log("Executing testDbPrimaryWithoutData");

    const db = getNewDb();
    const kSourceCollName = "collection";
    const kNss = db.getName() + "." + kSourceCollName;
    const primaryShard = st.shard0;
    const anotherShard = st.shard1;

    if (!isFcvGraterOrEqualTo("8.0")) {
        jsTestLog(
            "Skipping testCollectionOptionsMismatchAcrossShards test because required FCV is less than 8.0.",
        );
        return;
    }

    // Set a primary shard.
    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: primaryShard.shardName}),
    );

    // Create a tracked collection.
    assert.commandWorked(db.adminCommand({shardCollection: kNss, key: {x: 1}}));
    assertNoInconsistencies();

    const uuid = db.getCollectionInfos({name: kSourceCollName})[0].info.uuid;

    // Move all chunks out of the primary shard.
    const chunks = st.s.getDB("config").chunks.find({uuid: uuid}).toArray();
    assert(chunks.length > 0);
    chunks.forEach((chunk) => {
        assert.commandWorked(
            st.s.adminCommand({moveChunk: kNss, find: {x: chunk.min}, to: anotherShard.shardName}),
        );
    });

    // There should not be any inconsistency.
    assertNoInconsistencies();

    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testDbPrimaryWithoutDataAndUuidMismatch() {
    jsTest.log("Executing testDbPrimaryWithoutDataAndUuidMismatch");

    const db = getNewDb();
    const kSourceCollName = "collection";
    const kNss = db.getName() + "." + kSourceCollName;
    const primaryShard = st.shard0;
    const anotherShard = st.shard1;

    if (!isFcvGraterOrEqualTo("8.0")) {
        jsTestLog(
            "Skipping testCollectionOptionsMismatchAcrossShards test because required FCV is less than 8.0.",
        );
        return;
    }

    // Set a primary shard.
    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: primaryShard.shardName}),
    );

    // Create a tracked collection.
    assert.commandWorked(db.adminCommand({shardCollection: kNss, key: {x: 1}}));
    assertNoInconsistencies();

    const uuid = db.getCollectionInfos({name: kSourceCollName})[0].info.uuid;

    // Move all chunks out of the primary shard.
    const chunks = st.s.getDB("config").chunks.find({uuid: uuid}).toArray();
    assert(chunks.length > 0);
    chunks.forEach((chunk) => {
        assert.commandWorked(
            st.s.adminCommand({moveChunk: kNss, find: {x: chunk.min}, to: anotherShard.shardName}),
        );
    });

    // Drop the collection from the primary shard after moving all chunks out of the primary shard.
    primaryShard.getDB(db.getName()).runCommand({drop: kSourceCollName});
    primaryShard.getDB(db.getName()).runCommand({create: kSourceCollName});
    const uuidOnPrimaryShard = primaryShard
        .getDB(db.getName())
        .getCollectionInfos({name: kSourceCollName})[0].info.uuid;

    // Catch the inconsistency.
    const inconsistencies = checkMetadataConsistency(db);
    assert.neq(0, inconsistencies.length);
    assertCollectionOptionsMismatch(inconsistencies, [
        {shards: [primaryShard.shardName], options: {uuid: uuidOnPrimaryShard}},
        {shards: [anotherShard.shardName], options: {uuid: uuid}},
    ]);

    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testCollectionMissingOnDbPrimary() {
    jsTest.log("Executing testCollectionMissingOnDbPrimary");

    const db = getNewDb();
    const kSourceCollName = "collection";
    const kNss = db.getName() + "." + kSourceCollName;
    const primaryShard = st.shard0;
    const anotherShard = st.shard1;

    if (!isFcvGraterOrEqualTo("8.0")) {
        jsTestLog(
            "Skipping testCollectionOptionsMismatchAcrossShards test because required FCV is less than 8.0.",
        );
        return;
    }

    // Set a primary shard.
    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: primaryShard.shardName}),
    );

    // Create a tracked collection and place data in 2 shards.
    assert.commandWorked(db.adminCommand({shardCollection: kNss, key: {x: 1}}));
    assert.commandWorked(st.s.adminCommand({split: kNss, middle: {x: 0}}));
    assert.commandWorked(
        st.s.adminCommand({moveChunk: kNss, find: {x: 0}, to: anotherShard.shardName}),
    );
    assertNoInconsistencies();

    // Drop the collection from the primary shard after moving all chunks out of the primary shard.
    primaryShard.getDB(db.getName()).runCommand({drop: kSourceCollName});

    // Catch the inconsistency.
    const inconsistencies = checkMetadataConsistency(db);
    assert.eq(1, inconsistencies.length);
    assert.eq("MissingLocalCollection", inconsistencies[0].type, tojson(inconsistencies[0]));
    assert.eq(primaryShard.shardName, inconsistencies[0].details.shard, tojson(inconsistencies[0]));

    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testDbPrimaryWithoutDataAndCollectionMissing() {
    jsTest.log("Executing testDbPrimaryWithoutDataAndCollectionMissing");

    const db = getNewDb();
    const kSourceCollName = "collection";
    const kNss = db.getName() + "." + kSourceCollName;
    const primaryShard = st.shard0;
    const anotherShard = st.shard1;

    if (!isFcvGraterOrEqualTo("8.0")) {
        jsTestLog(
            "Skipping testCollectionOptionsMismatchAcrossShards test because required FCV is less than 8.0.",
        );
        return;
    }

    // Set a primary shard.
    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: primaryShard.shardName}),
    );

    // Create a tracked collection.
    assert.commandWorked(db.adminCommand({shardCollection: kNss, key: {x: 1}}));
    assertNoInconsistencies();

    const uuid = db.getCollectionInfos({name: kSourceCollName})[0].info.uuid;

    // Move all chunks out of the primary shard.
    const chunks = st.s.getDB("config").chunks.find({uuid: uuid}).toArray();
    assert(chunks.length > 0);
    chunks.forEach((chunk) => {
        assert.commandWorked(
            st.s.adminCommand({moveChunk: kNss, find: {x: chunk.min}, to: anotherShard.shardName}),
        );
    });

    // At this point there should not be any inconsistency.
    assertNoInconsistencies();

    // Drop the collection from the primary shard after moving all chunks out of the primary shard.
    primaryShard.getDB(db.getName()).runCommand({drop: kSourceCollName});

    // Catch the inconsistency.
    const inconsistencies = checkMetadataConsistency(db);
    assert.eq(1, inconsistencies.length);
    assert.eq("MissingLocalCollection", inconsistencies[0].type, tojson(inconsistencies[0]));
    assert.eq(primaryShard.shardName, inconsistencies[0].details.shard, tojson(inconsistencies[0]));

    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testFindingInconsistenciesWithDbPrimaryShardWithUnknownDbMetadata() {
    if (FeatureFlagUtil.isPresentAndEnabled(st.s, "AuthoritativeShardsDDL")) {
        jsTestLog(
            "Skipping test since featureFlagAuthoritativeShardsDDL is enabled and do " +
                "not refresh database metadata.",
        );
        return;
    }

    if (jsTest.options().storageEngine === "inMemory") {
        jsTestLog(
            "Skipping testFindingInconsistenciesWithDbPrimaryShardWithUnknownDbMetadata because " +
                "we need persistance to restart nodes",
        );
        return;
    }

    jsTest.log("Executing testFindingInconsistenciesWithDbPrimaryShardWithUnknownDbMetadata");

    const db_MisplacedCollection = getNewDb();
    assert.commandWorked(
        mongos.adminCommand({
            enableSharding: db_MisplacedCollection.getName(),
            primaryShard: st.shard0.shardName,
        }),
    );

    // Insert MisplacedCollection inconsistency in db_MisplacedCollection.
    assert.commandWorked(
        st.shard1.getDB(db_MisplacedCollection.getName()).coll.insert({_id: "foo"}),
    );

    // Restart nodes to clear filtering metadata to trigger a refresh with following operations.
    st.rs0.nodes.forEach((node) => {
        st.rs0.restart(node, undefined, undefined, false /* wait */);
    });

    // Waits for a stable primary.
    st.rs0.getPrimary();

    // Cluster level mode command.
    let inconsistencies = checkMetadataConsistency(mongos.getDB("admin"));

    // Check that there is a MisplacedCollection.
    assert.eq(1, inconsistencies.length, tojson(inconsistencies));

    // Clean up the databases to pass the hooks that detect inconsistencies.
    db_MisplacedCollection.dropDatabase();
    assertNoInconsistencies();
})();

(function testEmptyChunkHistory() {
    jsTest.log("Executing testEmptyChunkHistory");

    const db = getNewDb();
    const collName = "collection";
    const kNss = db.getName() + "." + collName;

    // Create sharded collection with unique chunk placed on shard0
    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
    );
    assert.commandWorked(db.adminCommand({shardCollection: kNss, key: {x: 1}}));
    assertNoInconsistencies();

    const chunk = findChunksUtil.findOneChunkByNs(st.s.getDB("config"), kNss, {
        shard: st.shard0.shardName,
    });

    // Artificially corrupt chunk (missing onCurrentShardSince field)
    {
        const onCurrentShardSince = chunk.onCurrentShardSince;
        assert.commandWorked(
            configDB.chunks.update({_id: chunk._id}, {$unset: {onCurrentShardSince: 1}}),
        );

        let inconsistencies = checkMetadataConsistency(db);
        // Direct edits to config.chunks desync the global catalog from the per-shard catalog when
        // authoritative shard CRUD is active: the same onCurrentShardSince divergence is reported
        // once from the in-memory shard catalog and a second time from the durable shard catalog.
        assert.eq(isAuthoritativeShardsCRUDEnabled ? 3 : 1, inconsistencies.length);
        const corruptedChunkHistory = inconsistencies.filter(
            (inc) => inc.type === "CorruptedChunkHistory",
        );
        assert.eq(1, corruptedChunkHistory.length, tojson(inconsistencies));
        assert.eq(
            "The onCurrentShardSince field is missing",
            corruptedChunkHistory[0].details.issue,
            tojson(inconsistencies),
        );
        if (isAuthoritativeShardsCRUDEnabled) {
            const inMemoryShardCatalog = inconsistencies.filter(
                (inc) =>
                    inc.type === "InconsistentShardCatalogCollectionMetadata" &&
                    inc.details.details.source === "inMemoryShardCatalog",
            );
            assert.eq(1, inMemoryShardCatalog.length, tojson(inconsistencies));
            assert.eq(
                "onCurrentShardSince",
                inMemoryShardCatalog[0].details.details.mismatch.mismatchedField,
                tojson(inconsistencies),
            );

            const durableShardCatalog = inconsistencies.filter(
                (inc) =>
                    inc.type === "InconsistentShardCatalogCollectionMetadata" &&
                    inc.details.details.source === "durableShardCatalog",
            );
            assert.eq(1, durableShardCatalog.length, tojson(inconsistencies));
            assert.eq(
                "onCurrentShardSince",
                durableShardCatalog[0].details.details.mismatch.mismatchedField,
                tojson(inconsistencies),
            );
        }

        // Restore correct value
        assert.commandWorked(
            configDB.chunks.update(
                {_id: chunk._id},
                {$set: {"onCurrentShardSince": onCurrentShardSince}},
            ),
        );
        assertNoInconsistencies();
    }

    // Artificially corrupt chunk (wrong firt shard in the history array)
    {
        const errMsg =
            "The first element in the history for this chunk must be the owning shard " +
            st.shard0.shardName +
            " but it is " +
            st.shard1.shardName;
        assert.commandWorked(
            configDB.chunks.update(
                {_id: chunk._id},
                {$set: {"history.0.shard": st.shard1.shardName}},
            ),
        );
        let inconsistencies = checkMetadataConsistency(db);
        assert.eq(1, inconsistencies.length, tojson(inconsistencies));
        const corruptedChunkHistory = inconsistencies.filter(
            (inc) => inc.type === "CorruptedChunkHistory",
        );
        assert.eq(1, corruptedChunkHistory.length, tojson(inconsistencies));
        assert.eq(errMsg, corruptedChunkHistory[0].details.issue, tojson(inconsistencies));

        // Restore correct value
        assert.commandWorked(
            configDB.chunks.update(
                {_id: chunk._id},
                {$set: {"history.0.shard": st.shard0.shardName}},
            ),
        );
        assertNoInconsistencies();
    }

    // Artificially corrupt chunk (empty history array)
    {
        assert.commandWorked(configDB.chunks.update({_id: chunk._id}, {$set: {history: []}}));
        let inconsistencies = checkMetadataConsistency(db);
        assert.eq(isAuthoritativeShardsCRUDEnabled ? 3 : 1, inconsistencies.length);
        const corruptedChunkHistory = inconsistencies.filter(
            (inc) => inc.type === "CorruptedChunkHistory",
        );
        assert.eq(1, corruptedChunkHistory.length, tojson(inconsistencies));
        assert.eq(
            "The history field is empty",
            corruptedChunkHistory[0].details.issue,
            tojson(inconsistencies),
        );
        if (isAuthoritativeShardsCRUDEnabled) {
            const inMemoryShardCatalog = inconsistencies.filter(
                (inc) =>
                    inc.type === "InconsistentShardCatalogCollectionMetadata" &&
                    inc.details.details.source === "inMemoryShardCatalog",
            );
            assert.eq(1, inMemoryShardCatalog.length, tojson(inconsistencies));
            assert.eq(
                "onCurrentShardSince",
                inMemoryShardCatalog[0].details.details.mismatch.mismatchedField,
                tojson(inconsistencies),
            );

            const durableShardCatalog = inconsistencies.filter(
                (inc) =>
                    inc.type === "InconsistentShardCatalogCollectionMetadata" &&
                    inc.details.details.source === "durableShardCatalog",
            );
            assert.eq(1, durableShardCatalog.length, tojson(inconsistencies));
            assert.eq(
                "onCurrentShardSince",
                durableShardCatalog[0].details.details.mismatch.mismatchedField,
                tojson(inconsistencies),
            );
        }
    }

    // Artificially corrupt chunk (missing history field)
    {
        assert.commandWorked(configDB.chunks.update({_id: chunk._id}, {$unset: {history: 1}}));

        let inconsistencies = checkMetadataConsistency(db);
        assert.eq(isAuthoritativeShardsCRUDEnabled ? 3 : 1, inconsistencies.length);
        const corruptedChunkHistory = inconsistencies.filter(
            (inc) => inc.type === "CorruptedChunkHistory",
        );
        assert.eq(1, corruptedChunkHistory.length, tojson(inconsistencies));
        assert.eq(
            "The history field is empty",
            corruptedChunkHistory[0].details.issue,
            tojson(inconsistencies),
        );
        if (isAuthoritativeShardsCRUDEnabled) {
            const inMemoryShardCatalog = inconsistencies.filter(
                (inc) =>
                    inc.type === "InconsistentShardCatalogCollectionMetadata" &&
                    inc.details.details.source === "inMemoryShardCatalog",
            );
            assert.eq(1, inMemoryShardCatalog.length, tojson(inconsistencies));
            assert.eq(
                "onCurrentShardSince",
                inMemoryShardCatalog[0].details.details.mismatch.mismatchedField,
                tojson(inconsistencies),
            );

            const durableShardCatalog = inconsistencies.filter(
                (inc) =>
                    inc.type === "InconsistentShardCatalogCollectionMetadata" &&
                    inc.details.details.source === "durableShardCatalog",
            );
            assert.eq(1, durableShardCatalog.length, tojson(inconsistencies));
            assert.eq(
                "onCurrentShardSince",
                durableShardCatalog[0].details.details.mismatch.mismatchedField,
                tojson(inconsistencies),
            );
        }
    }

    db.dropDatabase();
})();

(function testBucketCollectionWithoutValidView() {
    // TODO (SERVER-122979) to be blocked on the backport: do not ignore
    // MalformedTimeseriesBucketsCollection in multiversion suites
    const isMultiVersion = Boolean(jsTest.options().useRandomBinVersionsWithinReplicaSet);
    if (isMultiVersion) {
        return;
    }

    const db = getNewDb();
    if (areViewlessTimeseriesEnabled(db)) {
        return;
    }

    jsTest.log("Executing testBucketCollectionWithoutValidView");

    const collName = "coll";
    const bucketsCollName = getTimeseriesBucketsColl(collName);
    const fullNs = db.getName() + "." + bucketsCollName;

    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
    );

    // Create bucket collection without view backing it
    assert.commandWorked(
        st.rs0
            .getPrimary()
            .getDB(db.getName())
            .runCommand({
                applyOps: [
                    {
                        op: "c",
                        ns: db.getName() + ".$cmd",
                        o: {
                            create: bucketsCollName,
                            clusteredIndex: true,
                            timeseries: {timeField: "t"},
                        },
                    },
                ],
            }),
    );

    // Test missing view
    let inconsistencies = checkMetadataConsistency(mongos.getDB("admin"));
    assert.eq(1, inconsistencies.length, tojson(inconsistencies));
    assert.eq(
        "MalformedTimeseriesBucketsCollection",
        inconsistencies[0].type,
        tojson(inconsistencies),
    );
    assert.eq(
        fullNs + " is a bucket collection but is missing a valid view backing it",
        inconsistencies[0].details.issue,
        tojson(inconsistencies),
    );

    // create system.views
    assert.commandWorked(
        st.rs0
            .getPrimary()
            .getDB(db.getName())
            .runCommand({
                applyOps: [
                    {
                        op: "c",
                        ns: db.getName() + ".$cmd",
                        o: {create: "system.views"},
                    },
                ],
            }),
    );

    // Test view in invalid format
    assert.commandWorked(
        st.rs0
            .getPrimary()
            .getDB(db.getName())
            .runCommand({
                applyOps: [
                    {
                        op: "i",
                        ns: db.getName() + ".system.views",
                        o: {
                            _id: db.getName() + "." + collName,
                            viewOn: bucketsCollName,
                            pipeline: [],
                        },
                    },
                ],
            }),
    );

    inconsistencies = checkMetadataConsistency(mongos.getDB("admin"));
    assert.eq(1, inconsistencies.length, tojson(inconsistencies));
    assert.eq(
        "MalformedTimeseriesBucketsCollection",
        inconsistencies[0].type,
        tojson(inconsistencies),
    );
    assert.eq(
        fullNs + " is a bucket collection but is missing a valid view backing it",
        inconsistencies[0].details.issue,
        tojson(inconsistencies),
    );

    // Test collection instead of view
    assert.commandWorked(db.runCommand({drop: collName}));
    assert.commandWorked(
        st.rs0
            .getPrimary()
            .getDB(db.getName())
            .runCommand({
                applyOps: [
                    {
                        op: "c",
                        ns: db.getName() + ".$cmd",
                        o: {
                            create: bucketsCollName,
                            clusteredIndex: true,
                            timeseries: {timeField: "t"},
                        },
                    },
                ],
            }),
    );
    assert.commandWorked(
        st.rs0
            .getPrimary()
            .getDB(db.getName())
            .runCommand({
                applyOps: [
                    {
                        op: "c",
                        ns: db.getName() + ".$cmd",
                        o: {create: collName},
                    },
                ],
            }),
    );

    inconsistencies = checkMetadataConsistency(mongos.getDB("admin"));
    assert.eq(1, inconsistencies.length, tojson(inconsistencies));
    assert.eq(
        "MalformedTimeseriesBucketsCollection",
        inconsistencies[0].type,
        tojson(inconsistencies),
    );
    assert.eq(
        fullNs + " is a bucket collection but is missing a valid view backing it",
        inconsistencies[0].details.issue,
        tojson(inconsistencies),
    );

    db.dropDatabase();
})();

(function testBucketCollectionWithoutTimeseriesOptions() {
    // TODO (SERVER-122979) to be blocked on the backport: do not ignore
    // MalformedTimeseriesBucketsCollection in multiversion suites
    const isMultiVersion = Boolean(jsTest.options().useRandomBinVersionsWithinReplicaSet);
    if (isMultiVersion) {
        return;
    }

    const db = getNewDb();
    if (areViewlessTimeseriesEnabled(db)) {
        return;
    }

    jsTest.log("Executing testBucketCollectionWithoutTimeseriesOptions");

    const collName = "coll";
    const bucketsCollName = getTimeseriesBucketsColl(collName);
    const fullNs = db.getName() + "." + bucketsCollName;

    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
    );

    configureFailPoint(st.rs0.getPrimary(), "skipCreateTimeseriesBucketsWithoutOptionsCheck");
    assert.commandWorked(db.createCollection(bucketsCollName));

    let inconsistencies = checkMetadataConsistency(mongos.getDB("admin"));
    assert.eq(1, inconsistencies.length, tojson(inconsistencies));
    assert.eq(
        "MalformedTimeseriesBucketsCollection",
        inconsistencies[0].type,
        tojson(inconsistencies),
    );
    assert.eq(
        fullNs + " is a bucket collection but is missing the timeseries options",
        inconsistencies[0].details.issue,
        tojson(inconsistencies),
    );

    assert.commandWorked(
        st.rs0
            .getPrimary()
            .getDB(db.getName())
            .runCommand({
                applyOps: [
                    {
                        op: "c",
                        ns: db.getName() + ".$cmd",
                        o: {create: collName, viewOn: bucketsCollName, pipeline: []},
                    },
                ],
            }),
    );

    inconsistencies = checkMetadataConsistency(mongos.getDB("admin"));
    assert.eq(1, inconsistencies.length, tojson(inconsistencies));
    assert.eq(
        "MalformedTimeseriesBucketsCollection",
        inconsistencies[0].type,
        tojson(inconsistencies),
    );
    assert.eq(
        fullNs + " is a bucket collection but is missing the timeseries options",
        inconsistencies[0].details.issue,
        tojson(inconsistencies),
    );

    db.dropDatabase();
})();

(function testUniqueIndexWithNonSimpleCollationOnShardKeyPrefix() {
    jsTest.log("Executing testUniqueIndexWithNonSimpleCollationOnShardKeyPrefix");

    if (jsTest.options().storageEngine === "inMemory") {
        jsTest.log("Skipping test for in-memory storage engine");
        return;
    }

    function generateCollationInconsistency(shardRS) {
        shardRS.stopSet(undefined, true /* forRestart */, {
            skipCheckDBHashes: true,
            skipValidation: true,
        });

        for (let i = 0; i < shardRS.nodes.length; i++) {
            delete shardRS.nodes[i].fullOptions.shardsvr;
        }
        shardRS.startSet({}, true /* forRestart */);
        shardRS.waitForPrimary();

        const shardPrimary = shardRS.getPrimary();
        const shardDb = shardPrimary.getDB(db.getName());

        assert.commandWorked(
            shardDb.runCommand({
                collMod: collName,
                index: {name: "shardKey_extra_nonSimple_idx", prepareUnique: true},
            }),
        );
        assert.commandWorked(
            shardDb.runCommand({
                collMod: collName,
                index: {name: "shardKey_extra_nonSimple_idx", unique: true},
            }),
        );

        shardRS.stopSet(undefined, true /* forRestart */, {
            skipCheckDBHashes: true,
            skipValidation: true,
        });

        for (let i = 0; i < shardRS.nodes.length; i++) {
            shardRS.nodes[i].fullOptions.shardsvr = "";
        }
        shardRS.startSet({}, true /* forRestart */);
        shardRS.waitForPrimary();
    }

    const db = getNewDb();
    const collName = "uniqueIdxCollationColl";
    const ns = db.getName() + "." + collName;
    const coll = db[collName];
    const primaryShardRS = st.rs0;

    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
    );

    assert.commandWorked(mongos.adminCommand({shardCollection: ns, key: {shardKey: 1}}));

    assert.commandWorked(
        coll.createIndex(
            {shardKey: 1, extraField: 1},
            {collation: {locale: "en_US", strength: 2}, name: "shardKey_extra_nonSimple_idx"},
        ),
    );

    for (let i = 0; i < 10; i++) {
        assert.commandWorked(coll.insert({shardKey: i, extraField: "value_" + i}));
    }

    let inconsistencies = checkMetadataConsistency(db, {"checkIndexes": 1});
    assert.eq(
        0,
        inconsistencies.length,
        "Expected no inconsistencies before index modification: " + tojson(inconsistencies),
    );

    generateCollationInconsistency(primaryShardRS);
    inconsistencies = checkMetadataConsistency(db, {"checkIndexes": 1});
    jsTest.log("Inconsistencies found: " + tojson(inconsistencies));

    assert.eq(
        inconsistencies.length,
        1,
        "Expected inconsistencies for unique index with non-simple collation on shard key prefix",
    );

    // Generate inconsistency in the other shard.
    assert.commandWorked(st.s.adminCommand({split: ns, middle: {shardKey: 5}}));
    assert.commandWorked(
        st.s.adminCommand({moveChunk: ns, find: {shardKey: 5}, to: st.shard1.shardName}),
    );

    generateCollationInconsistency(st.rs1);
    inconsistencies = checkMetadataConsistency(db, {"checkIndexes": 1});
    jsTest.log("Inconsistencies found: " + tojson(inconsistencies));

    assert.eq(
        inconsistencies.length,
        2,
        "Expected inconsistencies for unique index with non-simple collation on shard key prefix",
    );

    // Unsplittable collections can have unique indexes with non-simple collations.
    assert(mongos.getCollection(ns).drop());
    for (let i = 0; i < 10; i++) {
        assert.commandWorked(coll.insert({key: i, extraField: "value_" + i}));
    }

    assert.commandWorked(
        coll.createIndex(
            {key: 1, extraField: 1},
            {collation: {locale: "en_US", strength: 2}, name: "key_extra_nonSimple_idx"},
        ),
    );

    assert.commandWorked(mongos.adminCommand({moveCollection: ns, toShard: st.shard1.shardName}));
    inconsistencies = checkMetadataConsistency(db, {"checkIndexes": 1});
    assert.eq(
        0,
        inconsistencies.length,
        "Expected no inconsistencies on unsplittable collections: " + tojson(inconsistencies),
    );

    db.dropDatabase();
})();

(function testLegacyShardCacheCollectionsPresentInconsistency() {
    if (!isAuthoritativeShardsCRUDEnabled) {
        return;
    }

    jsTest.log.info("Executing testLegacyShardCacheCollectionsPresentInconsistency");

    // This check only runs on shards that own at least one database as primary.
    const db = getNewDb();
    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
    );

    assertNoInconsistencies();

    // Simulate leftover legacy shard catalog cache collections on a fully upgraded shard.
    const configDB = st.rs0.getPrimary().getDB("config");
    const collNames = ["cache.databases", "cache.collections", "cache.chunks.testNs"];
    for (const collName of collNames) {
        assert.commandWorked(configDB.createCollection(collName));
    }

    const inconsistencies = checkMetadataConsistency(mongos.getDB("admin"));
    assert.eq(collNames.length, inconsistencies.length, {inconsistencies});
    for (const inconsistency of inconsistencies) {
        assert.eq("LegacyShardCacheCollectionsPresent", inconsistency.type, {inconsistencies});
        assert.eq(st.shard0.shardName, inconsistency.details.shard, {inconsistencies});
    }

    for (const collName of collNames) {
        assert.commandWorked(configDB.runCommand({drop: collName}));
    }
    assertNoInconsistencies();
    db.dropDatabase();
})();

(function testAuthoritativeShardCatalogCollectionsPresentInconsistency() {
    jsTest.log.info("Executing testAuthoritativeShardCatalogCollectionsPresentInconsistency");

    // This check only runs on shards that own at least one database as primary.
    const db = getNewDb();
    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
    );

    assertNoInconsistencies();

    assert.commandWorked(
        mongos.adminCommand({setFeatureCompatibilityVersion: lastLTSFCV, confirm: true}),
    );

    // Simulate leftover authoritative shard catalog collections on a fully downgraded shard.
    const configDB = st.rs0.getPrimary().getDB("config");
    const collNames = [
        "shard.catalog.databases",
        "shard.catalog.collections",
        "shard.catalog.chunks",
    ];
    for (const collName of collNames) {
        assert.commandWorked(configDB.getCollection(collName).insert({foo: "bar"}));
    }

    const inconsistencies = checkMetadataConsistency(mongos.getDB("admin"));
    assert.eq(collNames.length, inconsistencies.length, {inconsistencies});
    for (const inconsistency of inconsistencies) {
        assert.eq("AuthoritativeShardCatalogCollectionsPresent", inconsistency.type, {
            inconsistencies,
        });
        assert.eq(st.shard0.shardName, inconsistency.details.shard, {inconsistencies});
    }

    for (const collName of collNames) {
        assert.commandWorked(configDB.runCommand({drop: collName}));
    }
    assert.commandWorked(
        mongos.adminCommand({setFeatureCompatibilityVersion: latestFCV, confirm: true}),
    );
    assertNoInconsistencies();
    db.dropDatabase();
})();

(function testTransientSnapshotReadsErrorsDoNotBubbleUp() {
    const comment = "checkMetadataConsistencySnapshotReads";
    const db = getNewDb();

    jsTest.log("Executing testTransientSnapshotReadsErrorsDoNotBubbleUp");

    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
    );
    assert.commandWorked(
        mongos.adminCommand({shardCollection: db.coll.getFullName(), key: {x: 1}}),
    );

    const allNodes = [st.configRS, ...st.getAllShards()].flatMap((rs) => rs.nodes);
    const failPoints = allNodes.map((node) =>
        configureFailPoint(node, "failSnapshotReads", {comment}, {times: 2}),
    );

    let inconsistencies = checkMetadataConsistency(mongos.getDB("admin"), {comment});
    assert.eq(0, inconsistencies.length, {inconsistencies});

    const retriedOnSomeNode = allNodes.some((node) =>
        checkLog.checkContainsOnceJson(node, 13217503),
    );
    assert(retriedOnSomeNode, "Expected a metadata consistency check retry to be logged");

    inconsistencies = checkMetadataConsistency(db, {comment});
    assert.eq(0, inconsistencies.length, {inconsistencies});

    inconsistencies = checkMetadataConsistency(db.coll, {comment});
    assert.eq(0, inconsistencies.length, {inconsistencies});

    failPoints.forEach((fp) => fp.off());

    assertNoInconsistencies();
    db.dropDatabase();
})();

// The following tests exercise the enableCheckMetadataFullChunkChecks parameter, which selects
// between full (per-chunk) and soft (aggregate) shard-catalog vs global-catalog chunk comparisons.
// This comparison path only runs when authoritative shard CRUD is enabled, so the tests are skipped
// otherwise.

(function testSoftChunkChecksNoFalsePositives() {
    if (!isAuthoritativeShardsCRUDEnabled) {
        jsTestLog(
            "Skipping testSoftChunkChecksNoFalsePositives because authoritative shard CRUD is disabled",
        );
        return;
    }
    jsTest.log("Executing testSoftChunkChecksNoFalsePositives");

    const db = getNewDb();
    const collName = "coll";
    const kNss = db.getName() + "." + collName;

    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
    );
    assert.commandWorked(db.adminCommand({shardCollection: kNss, key: {x: 1}}));
    assert.commandWorked(db.adminCommand({split: kNss, middle: {x: 0}}));

    // A healthy sharded collection must report no inconsistencies with soft chunk checks enabled.
    assertNoInconsistencies(false);

    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testSoftChunkChecksDetectMissingDurableChunks() {
    if (!isAuthoritativeShardsCRUDEnabled) {
        jsTestLog(
            "Skipping testSoftChunkChecksDetectMissingDurableChunks because authoritative shard CRUD is disabled",
        );
        return;
    }
    jsTest.log("Executing testSoftChunkChecksDetectMissingDurableChunks");

    const db = getNewDb();
    const collName = "coll";
    const kNss = db.getName() + "." + collName;

    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
    );
    assert.commandWorked(db.adminCommand({shardCollection: kNss, key: {x: 1}}));

    const collUuid = configDB.collections.findOne({_id: kNss}).uuid;
    const shardCatalogChunks = durableShardCatalogChunks(st.rs0);
    const savedChunks = shardCatalogChunks.find({uuid: collUuid}).toArray();
    assert.gt(savedChunks.length, 0, savedChunks);

    // Remove the chunks from the durable shard catalog while the global catalog still owns them.
    // Even soft checks must report this since it is detected via chunk counts alone.
    assert.commandWorked(shardCatalogChunks.deleteMany({uuid: collUuid}));

    try {
        const inconsistencies = db
            .getCollection(collName)
            .checkMetadataConsistency({performStrictChunkChecksIfBelowThreshold: 0})
            .toArray();
        const missingDurableChunks = inconsistencies.filter(
            (inc) =>
                inc.type === "InconsistentShardCatalogCollectionMetadata" &&
                inc.details.details.reason ===
                    "Chunk entries not found in the durable shard catalog " +
                        "(config.shard.catalog.chunks)",
        );
        assert.eq(1, missingDurableChunks.length, tojson(inconsistencies));
    } finally {
        // Restore the durable shard catalog chunks before re-enabling full checks.
        assert.commandWorked(shardCatalogChunks.insertMany(savedChunks));
    }

    assertNoInconsistencies();
    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testFullVsSoftChunkCheckDivergence() {
    if (!isAuthoritativeShardsCRUDEnabled) {
        jsTestLog(
            "Skipping testFullVsSoftChunkCheckDivergence because authoritative shard CRUD is disabled",
        );
        return;
    }
    jsTest.log("Executing testFullVsSoftChunkCheckDivergence");

    const db = getNewDb();
    const collName = "coll";
    const kNss = db.getName() + "." + collName;

    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
    );
    assert.commandWorked(db.adminCommand({shardCollection: kNss, key: {x: 1}}));

    const collUuid = configDB.collections.findOne({_id: kNss}).uuid;
    const shardCatalogChunks = durableShardCatalogChunks(st.rs0);
    const chunk = shardCatalogChunks.findOne({uuid: collUuid});
    assert.neq(null, chunk, "expected a durable shard catalog chunk");
    const originalOnCurrentShardSince = chunk.onCurrentShardSince;
    const originalValidAfter = chunk.history[0].validAfter;

    // Corrupt a value field on the durable shard-catalog chunk only. The global catalog
    // (config.chunks) is left untouched, so the count and presence checks pass and the
    // config-server routing-table checks stay clean; only the per-chunk comparison diverges.
    // Bump both onCurrentShardSince and the first history validAfter so the durable chunk stays
    // internally consistent (otherwise the mismatch is caught by intra-chunk validation even in
    // soft mode) while still differing from the global catalog chunk.
    const bumpedTimestamp = new Timestamp(originalOnCurrentShardSince.getTime() + 1000, 0);
    assert.commandWorked(
        shardCatalogChunks.update(
            {_id: chunk._id},
            {
                $set: {
                    onCurrentShardSince: bumpedTimestamp,
                    "history.0.validAfter": bumpedTimestamp,
                },
            },
        ),
    );

    try {
        // Full checks compare every chunk field and must catch the durable shard-catalog mismatch.
        let inconsistencies = db.getCollection(collName).checkMetadataConsistency().toArray();
        const durableMismatch = inconsistencies.filter(
            (inc) => inc.type === "InconsistentShardCatalogCollectionMetadata",
        );
        assert.eq(1, durableMismatch.length, tojson(inconsistencies));

        // Soft checks only compare chunk counts, so the per-chunk mismatch is intentionally missed.
        inconsistencies = db
            .getCollection(collName)
            .checkMetadataConsistency({performStrictChunkChecksIfBelowThreshold: 0})
            .toArray();
        assert(
            !inconsistencies.some(
                (inc) => inc.type === "InconsistentShardCatalogCollectionMetadata",
            ),
            tojson(inconsistencies),
        );
    } finally {
        assert.commandWorked(
            shardCatalogChunks.update(
                {_id: chunk._id},
                {
                    $set: {
                        onCurrentShardSince: originalOnCurrentShardSince,
                        "history.0.validAfter": originalValidAfter,
                    },
                },
            ),
        );
    }

    assertNoInconsistencies();
    db.dropDatabase();
    assertNoInconsistencies();
})();

(function testSoftChunkChecksDetectShardVersionMismatch() {
    if (!isAuthoritativeShardsCRUDEnabled) {
        jsTestLog(
            "Skipping testSoftChunkChecksDetectShardVersionMismatch because authoritative shard CRUD is disabled",
        );
        return;
    }
    jsTest.log("Executing testSoftChunkChecksDetectShardVersionMismatch");

    const db = getNewDb();
    const collName = "coll";
    const kNss = db.getName() + "." + collName;

    assert.commandWorked(
        mongos.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
    );
    assert.commandWorked(db.adminCommand({shardCollection: kNss, key: {x: 1}}));

    const collUuid = configDB.collections.findOne({_id: kNss}).uuid;
    const shardCatalogChunks = durableShardCatalogChunks(st.rs0);
    const chunk = shardCatalogChunks.findOne({uuid: collUuid});
    assert.neq(null, chunk, "expected a durable shard catalog chunk");
    const originalLastmod = chunk.lastmod;

    // Bump only the durable shard-catalog chunk's lastmod. Soft checks derive the max chunk version
    // from the $max of lastmod, so this raises the durable max version above the global one while
    // the chunk count stays equal. The global catalog (config.chunks) is left untouched, so the
    // config-server routing-table checks stay clean and only the shard-vs-global version comparison
    // diverges.
    const bumpedLastmod = new Timestamp(originalLastmod.getTime() + 1000, 0);
    assert.commandWorked(
        shardCatalogChunks.update({_id: chunk._id}, {$set: {lastmod: bumpedLastmod}}),
    );

    try {
        const inconsistencies = db
            .getCollection(collName)
            .checkMetadataConsistency({performStrictChunkChecksIfBelowThreshold: 0})
            .toArray();
        const versionMismatch = inconsistencies.filter(
            (inc) =>
                inc.type === "InconsistentShardCatalogCollectionMetadata" &&
                inc.details.details.field === "shardVersion",
        );
        assert.eq(1, versionMismatch.length, tojson(inconsistencies));
    } finally {
        assert.commandWorked(
            shardCatalogChunks.update({_id: chunk._id}, {$set: {lastmod: originalLastmod}}),
        );
    }

    assertNoInconsistencies();
    db.dropDatabase();
    assertNoInconsistencies();
})();

st.stop();
