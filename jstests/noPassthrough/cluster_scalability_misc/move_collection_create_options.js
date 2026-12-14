/*
 * Tests moveCollection and reshardCollection commands with all non-internal collection options.
 * Time-series collections are covered by move_collection_create_options_timeseries.js.
 */
import {EncryptedClient} from "jstests/fle2/libs/encrypted_client_util.js";
import {
    insertDocuments,
    maxBytes,
    maxCount,
    runTestCases,
    validateCollection,
} from "jstests/noPassthrough/cluster_scalability_misc/libs/move_collection_create_options_util.js";

const testCases = [
    {
        name: "basic",
        createCollection: (conn, dbName, collName) => {
            assert.commandWorked(conn.getDB(dbName).runCommand({create: collName}));
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey);
        },
    },
    {
        name: "cappedBytes",
        createCollection: (conn, dbName, collName) => {
            assert.commandWorked(
                conn.getDB(dbName).runCommand({
                    create: collName,
                    capped: true,
                    size: maxBytes,
                }),
            );
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName, {
                // Doing batched inserts in a capped collection is not allowed.
                useBatch: false,
            });
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {
                expectedCollOpts: {
                    "capped": true,
                    "size": maxBytes,
                },
            });
        },
        // Cannot shard capped collections.
        expectedShardCollectionError: ErrorCodes.InvalidOptions,
    },
    {
        name: "cappedCount",
        createCollection: (conn, dbName, collName) => {
            assert.commandWorked(
                conn
                    .getDB(dbName)
                    .runCommand({create: collName, capped: true, max: maxCount, size: maxBytes}),
            );
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName, {
                // Doing batched inserts in a capped collection is not allowed.
                useBatch: false,
            });
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {
                expectedCollOpts: {
                    "capped": true,
                    "size": maxBytes,
                    "max": maxCount,
                },
            });
        },
        // Cannot shard capped collections.
        expectedShardCollectionError: ErrorCodes.InvalidOptions,
    },
    {
        name: "idIndex",
        createCollection: (conn, dbName, collName) => {
            assert.commandWorked(
                conn.getDB(dbName).runCommand({
                    create: collName,
                    idIndex: {key: {_id: 1}, name: "_id_", v: 2},
                }),
            );
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {
                expectedIndexes: [{key: {_id: 1}, name: "_id_", v: 2}],
            });
        },
    },
    {
        name: "storageEngine",
        createCollection: (conn, dbName, collName) => {
            assert.commandWorked(
                conn.getDB(dbName).runCommand({
                    create: collName,
                    storageEngine: {
                        wiredTiger: {configString: "allocation_size=4KB,internal_page_max=4KB"},
                    },
                }),
            );
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {
                expectedCollOpts: {
                    "storageEngine.wiredTiger.configString":
                        "allocation_size=4KB,internal_page_max=4KB",
                },
            });
        },
    },
    {
        name: "validator",
        createCollection: (conn, dbName, collName) => {
            assert.commandWorked(
                conn.getDB(dbName).runCommand({
                    create: collName,
                    validator: {z: {$gte: 0}},
                }),
            );
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {
                expectedCollOpts: {
                    "validator": {z: {$gte: 0}},
                },
            });
            const coll = conn.getDB(dbName).getCollection(collName);
            const doc = coll.findOne({z: 1});
            assert.commandFailedWithCode(
                coll.update(doc, {$set: {z: -1}}),
                ErrorCodes.DocumentValidationFailure,
            );
        },
    },
    {
        name: "validatorLevel",
        createCollection: (conn, dbName, collName) => {
            assert.commandWorked(
                conn.getDB(dbName).runCommand({
                    create: collName,
                    validator: {z: {$gte: 0}},
                    validationLevel: "strict",
                }),
            );
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {
                expectedCollOpts: {
                    "validator": {z: {$gte: 0}},
                    "validationLevel": "strict",
                },
            });
            const coll = conn.getDB(dbName).getCollection(collName);
            const doc = coll.findOne({z: 1});
            assert.commandFailedWithCode(
                coll.update(doc, {$set: {z: -1}}),
                ErrorCodes.DocumentValidationFailure,
            );
        },
    },
    {
        name: "indexOptionDefaults",
        createCollection: (conn, dbName, collName) => {
            assert.commandWorked(
                conn.getDB(dbName).runCommand({
                    create: collName,
                    indexOptionDefaults: {
                        storageEngine: {
                            wiredTiger: {configString: "allocation_size=4KB,internal_page_max=4KB"},
                        },
                    },
                }),
            );
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {
                expectedCollOpts: {
                    "indexOptionDefaults.storageEngine.wiredTiger.configString":
                        "allocation_size=4KB,internal_page_max=4KB",
                },
            });
        },
    },
    {
        name: "viewOn",
        createCollection: (conn, dbName, collName) => {
            const viewName = collName + "ViewEmptyPipeline";
            assert.commandWorked(
                conn.getDB(dbName).runCommand({
                    create: viewName,
                    viewOn: collName,
                    pipeline: [],
                }),
            );
            return dbName + "." + viewName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {expectNoShardingMetadata: true});
        },
        // Cannot move or shard a view.
        expectedMoveCollectionError: ErrorCodes.NamespaceNotFound,
        expectedShardCollectionError: ErrorCodes.CommandNotSupportedOnView,
    },
    {
        name: "pipeline",
        createCollection: (conn, dbName, collName) => {
            const viewName = collName + "ViewNonEmptyPipeline";
            assert.commandWorked(
                conn.getDB(dbName).runCommand({
                    create: viewName,
                    viewOn: collName,
                    pipeline: [{$match: {z: {$gte: 10}}}],
                }),
            );
            return dbName + "." + viewName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {expectNoShardingMetadata: true});
        },
        // Cannot move or shard a view.
        expectedShardCollectionError: ErrorCodes.CommandNotSupportedOnView,
        expectedMoveCollectionError: ErrorCodes.NamespaceNotFound,
    },
    {
        name: "simpleCollation",
        createCollection: (conn, dbName, collName) => {
            assert.commandWorked(
                conn.getDB(dbName).runCommand({create: collName, collation: {locale: "simple"}}),
            );
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {});
        },
    },
    {
        name: "nonSimpleCollation",
        createCollection: (conn, dbName, collName) => {
            assert.commandWorked(
                conn.getDB(dbName).runCommand({
                    create: collName,
                    collation: {locale: "en_US", strength: 1, caseLevel: false},
                }),
            );
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {
                expectedCollOpts: {
                    "collation.locale": "en_US",
                    "collation.strength": 1,
                    "collation.caseLevel": false,
                },
                expectedIndexes: [
                    {
                        v: 2,
                        key: {_id: 1},
                        name: "_id_",
                        "collation.locale": "en_US",
                        "collation.strength": 1,
                        "collation.caseLevel": false,
                    },
                ],
            });
        },
        // Cannot use a shard key whose supporting index has non-simple collation.
        expectedShardCollectionError: ErrorCodes.BadValue,
    },
    {
        name: "changeStreamPreAndPostImages",
        createCollection: (conn, dbName, collName) => {
            assert.commandWorked(
                conn
                    .getDB(dbName)
                    .runCommand({create: collName, changeStreamPreAndPostImages: {enabled: true}}),
            );
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {
                expectedCollOpts: {
                    "changeStreamPreAndPostImages.enabled": true,
                },
            });
        },
    },
    {
        name: "clusteredIndex",
        createCollection: (conn, dbName, collName) => {
            assert.commandWorked(
                conn.getDB(dbName).runCommand({
                    create: collName,
                    clusteredIndex: {key: {_id: 1}, unique: true, name: "clustered_index", v: 2},
                }),
            );
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {
                expectedCollOpts: {
                    "clusteredIndex": {key: {_id: 1}, unique: true, name: "clustered_index", v: 2},
                },
                expectedIndexes: [
                    {
                        v: 2,
                        key: {_id: 1},
                        name: "clustered_index",
                        unique: true,
                        clustered: true,
                    },
                ],
            });
        },
    },
    {
        name: "expireAfterSeconds",
        createCollection: (conn, dbName, collName) => {
            assert.commandWorked(
                conn
                    .getDB(dbName)
                    .getCollection(collName)
                    .createIndex({z: 1}, {name: "z_1", expireAfterSeconds: 5 * 3600}),
            );
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            insertDocuments(conn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {
                expectedIndexes: [
                    {
                        v: 2,
                        key: {z: 1},
                        name: "z_1",
                        expireAfterSeconds: 5 * 3600,
                    },
                ],
            });
        },
    },
    {
        name: "encryptedFields",
        shouldSkip: (conn) => !buildInfo().modules.includes("enterprise"),
        createCollection: (conn, dbName, collName) => {
            const encryptedClient = new EncryptedClient(conn, dbName);
            assert.commandWorked(
                encryptedClient.createEncryptionCollection(collName, {
                    encryptedFields: {
                        "fields": [
                            {
                                "path": "z",
                                "bsonType": "int",
                                "queries": {"queryType": "equality"}, // allow single object or array
                            },
                        ],
                    },
                }),
            );
            return dbName + "." + collName;
        },
        insertDocuments: (conn, dbName, collName) => {
            const encryptedClient = new EncryptedClient(conn, dbName);
            const encryptedConn = encryptedClient.getDB().getMongo();
            insertDocuments(encryptedConn, dbName, collName);
        },
        validateCollection: (conn, dbName, collName, shardKey) => {
            validateCollection(conn, dbName, collName, shardKey, {
                expectedCollOpts: {
                    "encryptedFields.escCollection": "enxcol_." + collName + ".esc",
                    "encryptedFields.ecocCollection": "enxcol_." + collName + ".ecoc",
                    "encryptedFields.fields.0.path": "z",
                    "encryptedFields.fields.0.bsonType": "int",
                    "encryptedFields.fields.0.queries.queryType": "equality",
                },
            });
        },
    },
];

runTestCases(testCases);
