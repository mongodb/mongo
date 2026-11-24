/**
 * Tests that commands that can be sent to secondaries for sharded collections can be "safe":
 * - When non-'available' read concern is specified (local in this case), the secondary participates
 *   in the shard versioning protocol and filters returned documents using its routing table cache.
 * - When 'available' read concern is specified, the secondary does not check shard version nor
 *   filters results.
 * - When no read concern is specified, the secondary defaults to 'available' read concern.
 *
 * If versioned secondary reads do not apply to a command, it should specify "skip" with the reason.
 *
 * The following fields are required for each command that is not skipped:
 *
 * - setUp: A function that does any set up (inserts, etc.) needed to check the command's results.
 * - command: The command to run, with all required options. Note, this field is also used to
 *            identify the operation in the system profiler.
 * - filter: [OPTIONAL] When specified, used instead of 'command' to identify the operation in the
 *           system profiler.
 * - checkResults: A function that asserts whether the command should succeed or fail. If the
 *                 command is expected to succeed, the function should assert the expected results.
 *                 *when the range has not been deleted from the donor.*
 * - checkAvailableReadConcernResults: Same as checkResults above, except asserts the expected
 *                                     results for the command run with read concern 'available'.
 * - behavior: Must be one of "unshardedOnly", "targetsPrimaryUsesConnectionVersioning" or
 * "versioned". Determines what system profiler checks are performed.
 * @tags: [
 *    requires_scripting,
 *    requires_profiling,
 * ]
 */
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {
    buildCommandProfile,
    profilerHasSingleMatchingEntryOrThrow,
    profilerHasZeroMatchingEntriesOrThrow,
} from "jstests/libs/profiler.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {
    commandsRemovedFromMongosSinceLastLTS
} from "jstests/sharding/libs/last_lts_mongos_commands.js";

let db = "test";
let coll = "foo";
let nss = db + "." + coll;

// Check that a test case is well-formed.
let validateTestCase = function(test) {
    assert(test.setUp && typeof test.setUp === "function");
    assert(test.command && typeof test.command === "object");
    assert(test.checkResults && typeof test.checkResults === "function");
    assert(test.checkAvailableReadConcernResults &&
           typeof test.checkAvailableReadConcernResults === "function");
    assert(
        test.behavior === "unshardedOnly" ||
            test.behavior === "targetsPrimaryUsesConnectionVersioning" ||
            test.behavior === "versioned",
    );
};

let testCases = {
    _addShard: {skip: "primary only"},
    _shardsvrCloneCatalogData: {skip: "primary only"},
    _clusterQueryWithoutShardKey: {skip: "internal command"},
    _clusterWriteWithoutShardKey: {skip: "internal command"},
    _configsvrAddShard: {skip: "primary only"},
    _configsvrAddShardToZone: {skip: "primary only"},
    _configsvrBalancerCollectionStatus: {skip: "primary only"},
    _configsvrBalancerStart: {skip: "primary only"},
    _configsvrBalancerStatus: {skip: "primary only"},
    _configsvrBalancerStop: {skip: "primary only"},
    _configsvrCheckClusterMetadataConsistency: {skip: "internal command"},
    _configsvrCheckMetadataConsistency: {skip: "internal command"},
    _configsvrClearJumboFlag: {skip: "primary only"},
    _configsvrCommitChunksMerge: {skip: "primary only"},
    _configsvrCommitChunkMigration: {skip: "primary only"},
    _configsvrCommitChunkSplit: {skip: "primary only"},
    _configsvrCommitMergeAllChunksOnShard: {skip: "primary only"},
    _configsvrCommitMergeAllPrecomputedChunksOnShard: {skip: "primary only"},
    _configsvrCommitMergeChunks: {skip: "primary only"},
    _configsvrCommitMoveRange: {skip: "primary only"},
    _configsvrCommitSplitChunk: {skip: "primary only"},
    _configsvrConfigureCollectionBalancing: {skip: "primary only"},
    _configsvrMoveRange: {skip: "primary only"},
    _configsvrRemoveShardFromZone: {skip: "primary only"},
    _configsvrRemoveTags: {skip: "primary only"},
    _configsvrResetPlacementHistory: {skip: "primary only"},
    _configsvrReshardCollection: {skip: "primary only"},
    _configsvrSetAllowMigrations: {skip: "primary only"},
    _configsvrSetClusterParameter: {skip: "primary only"},
    _configsvrSetUserWriteBlockMode: {skip: "primary only"},
    _configsvrTransitionFromDedicatedConfigServer: {skip: "primary only"},
    _configsvrTransitionToDedicatedConfigServer: {skip: "primary only"},
    _configsvrUpdateZoneKeyRange: {skip: "primary only"},
    _dropConnectionsToMongot: {skip: "internal command"},
    _dropMirrorMaestroConnections: {skip: "internal command"},
    _flushReshardingStateChange: {skip: "does not return user data"},
    _flushRoutingTableCacheUpdates: {skip: "does not return user data"},
    _flushRoutingTableCacheUpdatesWithWriteConcern: {skip: "does not return user data"},
    _getUserCacheGeneration: {skip: "does not return user data"},
    _hashBSONElement: {skip: "does not return user data"},
    _isSelf: {skip: "does not return user data"},
    _killOperations: {skip: "does not return user data"},
    _mergeAuthzCollections: {skip: "primary only"},
    _migrateClone: {skip: "primary only"},
    _mirrorMaestroConnPoolStats: {skip: "internal command"},
    _mongotConnPoolStats: {skip: "internal command"},
    _shardsvrBeginMigrationBlockingOperation: {skip: "primary only"},
    _shardsvrCheckMetadataConsistency: {skip: "internal command"},
    _shardsvrCheckMetadataConsistencyParticipant: {skip: "internal command"},
    _shardsvrCheckMetadataConsistencySecondaryParticipant: {skip: "internal command"},
    _shardsvrCleanupStructuredEncryptionData: {skip: "primary only"},
    _shardsvrCloneAuthoritativeMetadata: {skip: "primary only"},
    _shardsvrCompactStructuredEncryptionData: {skip: "primary only"},
    _shardsvrCoordinateMultiUpdate: {skip: "primary only"},
    _shardsvrEndMigrationBlockingOperation: {skip: "primary only"},
    _shardsvrMergeAllChunksOnShard: {skip: "primary only"},
    _shardsvrMovePrimary: {skip: "primary only"},
    _shardsvrMovePrimaryEnterCriticalSection: {skip: "primary only"},
    _shardsvrMovePrimaryExitCriticalSection: {skip: "primary only"},
    _shardsvrMoveRange: {skip: "primary only"},
    _shardsvrSplitChunk: {skip: "primary only"},
    _flushShardRegistry: {skip: "internal command"},
    _recvChunkAbort: {skip: "primary only"},
    _recvChunkCommit: {skip: "primary only"},
    _recvChunkReleaseCritSec: {skip: "primary only"},
    _recvChunkStart: {skip: "primary only"},
    _recvChunkStatus: {skip: "primary only"},
    _transferMods: {skip: "primary only"},
    abortMoveCollection: {skip: "primary only"},
    abortReshardCollection: {skip: "primary only"},
    abortRewriteCollection: {skip: "primary only"},
    abortTransaction: {skip: "primary only"},
    abortUnshardCollection: {skip: "primary only"},
    addShard: {skip: "primary only"},
    addShardToZone: {skip: "primary only"},
    aggregate: {
        setUp: function(mongosConn) {
            assert.commandWorked(mongosConn.getCollection(nss).insert({x: 1}));
        },
        command: {aggregate: coll, pipeline: [{$match: {x: 1}}], cursor: {batchSize: 10}},
        checkResults: function(res) {
            // The command should work and return correct results.
            assert.commandWorked(res);
            assert.eq(1, res.cursor.firstBatch.length, tojson(res));
        },
        checkAvailableReadConcernResults: function(res) {
            // The command should work and return orphaned results.
            assert.commandWorked(res);
            assert.eq(1, res.cursor.firstBatch.length, tojson(res));
        },
        behavior: "versioned",
    },
    analyze: {skip: "primary only"},
    analyzeShardKey: {skip: "only support readConcern 'local'"},
    appendOplogNote: {skip: "primary only"},
    applyOps: {skip: "primary only"},
    authSchemaUpgrade: {skip: "primary only"},
    authenticate: {skip: "does not return user data"},
    autoSplitVector: {skip: "primary only"},
    balancerCollectionStatus: {skip: "primary only"},
    balancerStart: {skip: "primary only"},
    balancerStatus: {skip: "primary only"},
    balancerStop: {skip: "primary only"},
    buildInfo: {skip: "does not return user data"},
    bulkWrite: {skip: "primary only"},
    checkMetadataConsistency: {skip: "primary only"},
    checkShardingIndex: {skip: "primary only"},
    cleanupOrphaned: {skip: "primary only"},
    cleanupStructuredEncryptionData: {skip: "does not return user data"},
    clearJoinPlanCache: {skip: "does not return user data"},
    clearJumboFlag: {skip: "primary only"},
    clearLog: {skip: "does not return user data"},
    clone: {skip: "primary only"},
    cloneCollectionAsCapped: {skip: "primary only"},
    clusterAbortTransaction: {skip: "already tested by 'abortTransaction' tests on mongos"},
    clusterAggregate: {skip: "already tested by 'aggregate' tests on mongos"},
    clusterBulkWrite: {skip: "already tested by 'bulkWrite' tests on mongos"},
    clusterCommitTransaction: {skip: "already tested by 'commitTransaction' tests on mongos"},
    clusterCount: {skip: "already tested by 'count' tests on mongos"},
    clusterDelete: {skip: "already tested by 'delete' tests on mongos"},
    clusterFind: {skip: "already tested by 'find' tests on mongos"},
    clusterGetMore: {skip: "already tested by 'getMore' tests on mongos"},
    clusterInsert: {skip: "already tested by 'insert' tests on mongos"},
    clusterReleaseMemory: {skip: "already tested by 'releaseMemory' tests on mongos"},
    clusterUpdate: {skip: "already tested by 'update' tests on mongos"},
    commitReshardCollection: {skip: "primary only"},
    commitShardRemoval: {skip: "primary only"},
    commitTransaction: {skip: "primary only"},
    commitTransitionToDedicatedConfigServer: {skip: "primary only"},
    configureCollectionBalancing: {skip: "does not return user data"},
    collMod: {skip: "primary only"},
    collStats: {skip: "does not return user data"},
    compact: {skip: "does not return user data"},
    compactStructuredEncryptionData: {skip: "does not return user data"},
    configureFailPoint: {skip: "does not return user data"},
    configureQueryAnalyzer: {skip: "does not return user data"},
    connPoolStats: {skip: "does not return user data"},
    connPoolSync: {skip: "does not return user data"},
    connectionStatus: {skip: "does not return user data"},
    convertToCapped: {skip: "primary only"},
    coordinateCommitTransaction: {skip: "unimplemented. Serves only as a stub."},
    count: {
        setUp: function(mongosConn) {
            assert.commandWorked(mongosConn.getCollection(nss).insert({x: 1}));
        },
        command: {count: coll, query: {x: 1}},
        checkResults: function(res) {
            // The command should work and return correct results.
            assert.commandWorked(res);
            assert.eq(1, res.n, tojson(res));
        },
        checkAvailableReadConcernResults: function(res) {
            // The command should work and return orphaned results.
            assert.commandWorked(res);
            assert.eq(1, res.n, tojson(res));
        },
        behavior: "versioned",
    },
    cpuload: {skip: "does not return user data"},
    create: {skip: "primary only"},
    createIndexes: {skip: "primary only"},
    createRole: {skip: "primary only"},
    createSearchIndexes: {skip: "does not return user data"},
    createUnsplittableCollection: {skip: "primary only"},
    createUser: {skip: "primary only"},
    currentOp: {skip: "does not return user data"},
    dataSize: {skip: "does not return user data"},
    dbHash: {skip: "does not return user data"},
    dbStats: {skip: "does not return user data"},
    delete: {skip: "primary only"},
    distinct: {
        setUp: function(mongosConn) {
            assert.commandWorked(mongosConn.getCollection(nss).insert({x: 1}));
            assert.commandWorked(mongosConn.getCollection(nss).insert({x: 1}));
        },
        command: {distinct: coll, key: "x"},
        checkResults: function(res) {
            assert.commandWorked(res);
            assert.eq(1, res.values.length, tojson(res));
        },
        checkAvailableReadConcernResults: function(res) {
            // The command should work and return orphaned results.
            assert.commandWorked(res);
            assert.eq(1, res.values.length, tojson(res));
        },
        behavior: "versioned",
    },
    drop: {skip: "primary only"},
    dropAllRolesFromDatabase: {skip: "primary only"},
    dropAllUsersFromDatabase: {skip: "primary only"},
    dropConnections: {skip: "does not return user data"},
    dropDatabase: {skip: "primary only"},
    dropIndexes: {skip: "primary only"},
    dropRole: {skip: "primary only"},
    dropSearchIndex: {skip: "does not return user data"},
    dropUser: {skip: "primary only"},
    echo: {skip: "does not return user data"},
    enableSharding: {skip: "primary only"},
    endSessions: {skip: "does not return user data"},
    eseRotateActiveKEK: {skip: "does not return user data"},
    explain: {skip: "test case to be added"},
    features: {skip: "does not return user data"},
    filemd5: {skip: "does not return user data"},
    find: {
        setUp: function(mongosConn) {
            assert.commandWorked(mongosConn.getCollection(nss).insert({x: 1}));
        },
        command: {find: coll, filter: {x: 1}},
        checkResults: function(res) {
            // The command should work and return correct results.
            assert.commandWorked(res);
            assert.eq(1, res.cursor.firstBatch.length, tojson(res));
        },
        checkAvailableReadConcernResults: function(res) {
            // The command should work and return orphaned results.
            assert.commandWorked(res);
            assert.eq(1, res.cursor.firstBatch.length, tojson(res));
        },
        behavior: "versioned",
    },
    findAndModify: {skip: "primary only"},
    flushRouterConfig: {skip: "does not return user data"},
    forceerror: {skip: "does not return user data"},
    fsync: {skip: "does not return user data"},
    fsyncUnlock: {skip: "does not return user data"},
    getAuditConfig: {skip: "does not return user data"},
    getChangeStreamState: {skip: "removed in v8.3"},
    getClusterParameter: {skip: "does not return user data"},
    getCmdLineOpts: {skip: "does not return user data"},
    getDatabaseVersion: {skip: "does not return user data"},
    getDefaultRWConcern: {skip: "does not return user data"},
    getDiagnosticData: {skip: "does not return user data"},
    getESECMKIdentifierListStatus: {skip: "does not return user data"},
    getESERotateActiveKEKStatus: {skip: "does not return user data"},
    getLog: {skip: "does not return user data"},
    getMetricsFilteringAllowlist: {skip: "does not return user data"},
    getMore: {skip: "shard version already established"},
    getParameter: {skip: "does not return user data"},
    getQueryableEncryptionCountInfo: {skip: "primary only"},
    getShardMap: {skip: "does not return user data"},
    getShardVersion: {skip: "primary only"},
    getTrafficRecordingStatus: {skip: "does not return user data"},
    getTransitionToDedicatedConfigServerStatus: {skip: "internal command"},
    godinsert: {skip: "for testing only"},
    grantPrivilegesToRole: {skip: "primary only"},
    grantRolesToRole: {skip: "primary only"},
    grantRolesToUser: {skip: "primary only"},
    handshake: {skip: "does not return user data"},
    hello: {skip: "does not return user data"},
    hostInfo: {skip: "does not return user data"},
    insert: {skip: "primary only"},
    invalidateUserCache: {skip: "does not return user data"},
    isdbgrid: {skip: "does not return user data"},
    isMaster: {skip: "does not return user data"},
    killCursors: {skip: "does not return user data"},
    killAllSessions: {skip: "does not return user data"},
    killAllSessionsByPattern: {skip: "does not return user data"},
    killOp: {skip: "does not return user data"},
    killSessions: {skip: "does not return user data"},
    listCollections: {skip: "primary only"},
    listCommands: {skip: "does not return user data"},
    listDatabases: {skip: "primary only"},
    listIndexes: {skip: "primary only"},
    listSearchIndexes: {skip: "does not return user data"},
    listShards: {skip: "does not return user data"},
    lockInfo: {skip: "does not return user data"},
    logApplicationMessage: {skip: "primary only"},
    logMessage: {skip: "does not return user data"},
    logRotate: {skip: "does not return user data"},
    logout: {skip: "does not return user data"},
    makeSnapshot: {skip: "does not return user data"},
    mapReduce: {
        setUp: function(mongosConn) {
            assert.commandWorked(mongosConn.getCollection(nss).insert({x: 1}));
            assert.commandWorked(mongosConn.getCollection(nss).insert({x: 1}));
        },
        command: {
            mapReduce: coll,
            map: function() {
                emit(this.x, 1);
            },
            reduce: function(key, values) {
                return Array.sum(values);
            },
            out: {inline: 1},
        },
        filter: {
            aggregate: coll,
            "pipeline": {
                $in: [
                    // There are two possible versions of this pipeline; the only difference is the
                    // presence/absence of the $willBeMerged field, which depends on whether or not
                    // the pipeline needs to be merged on the router. We can't predict which case we
                    // will get on upgrade/downgrade suites, so we allow either.
                    [
                        {
                            "$project": {
                                "emits": {
                                    "$_internalJsEmit": {
                                        "eval":
                                            "function() {\n                emit(this.x, 1);\n            }",
                                        "this": "$$ROOT",
                                    },
                                },
                                "_id": false,
                            },
                        },
                        {"$unwind": {"path": "$emits"}},
                        {
                            "$group": {
                                "_id": "$emits.k",
                                "value": {
                                    "$_internalJsReduce": {
                                        "data": "$emits",
                                        "eval":
                                            "function(key, values) {\n                return Array.sum(values);\n            }",
                                    },
                                },
                            },
                        },
                    ],
                    [
                        {
                            "$project": {
                                "emits": {
                                    "$_internalJsEmit": {
                                        "eval":
                                            "function() {\n                emit(this.x, 1);\n            }",
                                        "this": "$$ROOT",
                                    },
                                },
                                "_id": false,
                            },
                        },
                        {"$unwind": {"path": "$emits"}},
                        {
                            "$group": {
                                "_id": "$emits.k",
                                "value": {
                                    "$_internalJsReduce": {
                                        "data": "$emits",
                                        "eval":
                                            "function(key, values) {\n                return Array.sum(values);\n            }",
                                    },
                                },
                                "$willBeMerged": false,
                            },
                        },
                    ],
                ],
            },
        },
        checkResults: function(res) {
            assert.commandWorked(res);
            assert.eq(1, res.results.length, tojson(res));
            assert.eq(1, res.results[0]._id, tojson(res));
            assert.eq(2, res.results[0].value, tojson(res));
        },
        checkAvailableReadConcernResults: function(res) {
            assert.commandWorked(res);
            assert.eq(1, res.results.length, tojson(res));
            assert.eq(1, res.results[0]._id, tojson(res));
            assert.eq(2, res.results[0].value, tojson(res));
        },
        behavior: "versioned",
    },
    mergeAllChunksOnShard: {skip: "primary only"},
    mergeChunks: {skip: "primary only"},
    moveChunk: {skip: "primary only"},
    moveCollection: {skip: "primary only"},
    movePrimary: {skip: "primary only"},
    moveRange: {skip: "primary only"},
    multicast: {skip: "does not return user data"},
    netstat: {skip: "does not return user data"},
    oidcListKeys: {skip: "does not return user data"},
    oidcRefreshKeys: {skip: "does not return user data"},
    ping: {skip: "does not return user data"},
    planCacheClear: {skip: "does not return user data"},
    planCacheClearFilters: {skip: "does not return user data"},
    planCacheListFilters: {skip: "does not return user data"},
    planCacheSetFilter: {skip: "does not return user data"},
    profile: {skip: "primary only"},
    reapLogicalSessionCacheNow: {skip: "does not return user data"},
    recreateRangeDeletionTasks: {skip: "primary only"},
    refineCollectionShardKey: {skip: "primary only"},
    refreshLogicalSessionCacheNow: {skip: "does not return user data"},
    refreshSessions: {skip: "does not return user data"},
    releaseMemory: {skip: "does not return user data"},
    removeShard: {skip: "primary only"},
    removeShardFromZone: {skip: "primary only"},
    renameCollection: {skip: "primary only"},
    replicateSearchIndexCommand: {skip: "internal command"},
    replSetAbortPrimaryCatchUp: {skip: "does not return user data"},
    replSetFreeze: {skip: "does not return user data"},
    replSetGetConfig: {skip: "does not return user data"},
    replSetGetRBID: {skip: "does not return user data"},
    replSetGetStatus: {skip: "does not return user data"},
    replSetHeartbeat: {skip: "does not return user data"},
    replSetInitiate: {skip: "does not return user data"},
    replSetMaintenance: {skip: "does not return user data"},
    replSetReconfig: {skip: "does not return user data"},
    replSetRequestVotes: {skip: "does not return user data"},
    replSetStepDown: {skip: "does not return user data"},
    replSetStepUp: {skip: "does not return user data"},
    replSetSyncFrom: {skip: "does not return user data"},
    replSetTest: {skip: "does not return user data"},
    replSetUpdatePosition: {skip: "does not return user data"},
    replSetResizeOplog: {skip: "does not return user data"},
    resetPlacementHistory: {skip: "primary only"},
    reshardCollection: {skip: "primary only"},
    resync: {skip: "primary only"},
    revokePrivilegesFromRole: {skip: "primary only"},
    revokeRolesFromRole: {skip: "primary only"},
    revokeRolesFromUser: {skip: "primary only"},
    rewriteCollection: {skip: "primary only"},
    rolesInfo: {skip: "primary only"},
    rotateCertificates: {skip: "does not return user data"},
    rotateFTDC: {skip: "does not return user data"},
    saslContinue: {skip: "primary only"},
    saslStart: {skip: "primary only"},
    sbe: {skip: "internal command"},
    serverStatus: {skip: "does not return user data"},
    setAllowMigrations: {skip: "primary only"},
    setAuditConfig: {skip: "does not return user data"},
    setCommittedSnapshot: {skip: "does not return user data"},
    setDefaultRWConcern: {skip: "primary only"},
    setIndexCommitQuorum: {skip: "primary only"},
    setFeatureCompatibilityVersion: {skip: "primary only"},
    setProfilingFilterGlobally: {skip: "does not return user data"},
    setParameter: {skip: "does not return user data"},
    setShardVersion: {skip: "does not return user data"},
    setChangeStreamState: {skip: "removed in v8.3"},
    setClusterParameter: {skip: "does not return user data"},
    setQuerySettings: {skip: "does not return user data"},
    removeQuerySettings: {skip: "does not return user data"},
    setUserWriteBlockMode: {skip: "primary only"},
    shardCollection: {skip: "primary only"},
    shardDrainingStatus: {skip: "internal command"},
    shardingState: {skip: "does not return user data"},
    shutdown: {skip: "does not return user data"},
    sleep: {skip: "does not return user data"},
    split: {skip: "primary only"},
    splitVector: {skip: "primary only"},
    startRecordingTraffic: {skip: "Renamed to startTrafficRecording"},
    stopRecordingTraffic: {skip: "Renamed to stopTrafficRecording"},
    startShardDraining: {skip: "primary only"},
    startTrafficRecording: {skip: "does not return user data"},
    startTransitionToDedicatedConfigServer: {skip: "primary only"},
    startSession: {skip: "does not return user data"},
    stopShardDraining: {skip: "primary only"},
    stopTrafficRecording: {skip: "does not return user data"},
    stopTransitionToDedicatedConfigServer: {skip: "primary only"},
    sysprofile: {skip: "internal command"},
    testDeprecation: {skip: "does not return user data"},
    testDeprecationInVersion2: {skip: "does not return user data"},
    testInternalTransactions: {skip: "primary only"},
    testRemoval: {skip: "does not return user data"},
    testVersions1And2: {skip: "does not return user data"},
    testVersion2: {skip: "does not return user data"},
    upgradeDowngradeViewlessTimeseries: {skip: "primary only"},
    top: {skip: "does not return user data"},
    transitionFromDedicatedConfigServer: {skip: "primary only"},
    transitionToDedicatedConfigServer: {skip: "primary only"},
    transitionToShardedCluster: {skip: "primary only"},
    unshardCollection: {skip: "primary only"},
    untrackUnshardedCollection: {skip: "primary only"},
    update: {skip: "primary only"},
    updateESECMKIdentifierList: {skip: "does not return user data"},
    updateMetricsFilteringAllowlist: {skip: "does not return user data"},
    updateRole: {skip: "primary only"},
    updateSearchIndex: {skip: "does not return user data"},
    updateUser: {skip: "primary only"},
    updateZoneKeyRange: {skip: "primary only"},
    usersInfo: {skip: "primary only"},
    validate: {skip: "does not return user data"},
    validateDBMetadata: {skip: "does not return user data"},
    waitForFailPoint: {skip: "does not return user data"},
    getShardingReady: {skip: "does not return user data"},
    whatsmyuri: {skip: "does not return user data"},
    wiredTigerRepair: {skip: "does not return user data"},
};

commandsRemovedFromMongosSinceLastLTS.forEach(function(cmd) {
    testCases[cmd] = {skip: "must define test coverage for backwards compatibility"};
});

// Set the secondaries to priority 0 to prevent the primaries from stepping down.
let rsOpts = {nodes: [{}, {rsConfig: {priority: 0}}]};
let st = new ShardingTest({mongos: 2, shards: {rs0: rsOpts, rs1: rsOpts}});

let donorShardPrimary = st.rs0.getPrimary();
let recipientShardPrimary = st.rs1.getPrimary();
let donorShardSecondary = st.rs0.getSecondary();
let recipientShardSecondary = st.rs1.getSecondary();

const authoritativeDDL =
    FeatureFlagUtil.isPresentAndEnabled(st.s.getDB("admin"), "AuthoritativeShardsDDL");

if (authoritativeDDL) {
    // On the authoritative path, kShardCatalogCommit updates the donor secondary to version
    // X+1 before moveChunk returns, so versioned reads return StaleConfig. mapReduce's
    // internal retry logic then connects directly to the secondary host that returned
    // StaleConfig; the shard registry only tracks primaries, so getShardForHostNoReload
    // returns null and the retry fails with ShardNotFound.
    testCases.mapReduce.skip = "ShardNotFound in mapReduce retry path on authoritative DDL " +
        "path (secondary host not in shard registry)";
}

let freshMongos = st.s0;
let staleMongos = st.s1;

let res = st.s.adminCommand({listCommands: 1});
assert.commandWorked(res);

let commands = Object.keys(res.commands);
for (let command of commands) {
    let test = testCases[command];
    assert(test !== undefined,
           "coverage failure: must define a safe secondary reads test for " + command);

    if (test.skip !== undefined) {
        print("skipping " + command + ": " + test.skip);
        continue;
    }
    validateTestCase(test);

    jsTest.log("testing command " + tojson(test.command));

    assert.commandWorked(
        freshMongos.adminCommand({enableSharding: db, primaryShard: st.shard0.shardName}));
    assert.commandWorked(freshMongos.adminCommand({shardCollection: nss, key: {x: 1}}));

    // We do this because we expect staleMongos to see that the collection is sharded, which
    // it may not if the "nearest" config server it contacts has not replicated the
    // shardCollection writes (or has not heard that they have reached a majority).
    st.configRS.awaitReplication();

    assert.commandWorked(freshMongos.adminCommand({split: nss, middle: {x: 0}}));

    // Do dummy read from the stale mongos so it loads the routing table into memory once.
    // Additionally, do a secondary read to ensure that the secondary has loaded the initial
    // routing table -- the first read to the primary will refresh the mongos' shardVersion,
    // which will then be used against the secondary to ensure the secondary is fresh.
    assert.commandWorked(staleMongos.getDB(db).runCommand({find: coll}));
    assert.commandWorked(
        freshMongos.getDB(db).runCommand(
            {find: coll, $readPreference: {mode: "secondary"}, readConcern: {"level": "local"}}),
    );

    // Do any test-specific setup.
    test.setUp(staleMongos);

    // Wait for replication as a safety net, in case the individual setup function for a test
    // case did not specify writeConcern itself
    st.rs0.awaitReplication();
    st.rs1.awaitReplication();

    assert.commandWorked(recipientShardPrimary.getDB(db).setProfilingLevel(2));
    assert.commandWorked(donorShardSecondary.getDB(db).setProfilingLevel(2));
    assert.commandWorked(recipientShardSecondary.getDB(db).setProfilingLevel(2));

    // Suspend range deletion on the donor shard.
    donorShardPrimary.adminCommand({configureFailPoint: "suspendRangeDeletion", mode: "alwaysOn"});

    // Do a moveChunk from the fresh mongos to make the other mongos stale.
    // Use {w:2} (all) write concern so the metadata change gets persisted to the secondary
    // before stalely versioned commands are sent against the secondary.
    assert.commandWorked(
        freshMongos.adminCommand({
            moveChunk: nss,
            find: {x: 0},
            to: st.shard1.shardName,
            _secondaryThrottle: true,
            writeConcern: {w: 2},
        }),
    );
    st.awaitReplicationOnShards();

    let cmdReadPrefSecondary =
        Object.assign({}, test.command, {$readPreference: {mode: "secondary"}});
    let cmdPrefSecondaryConcernAvailable =
        Object.assign({}, cmdReadPrefSecondary, {readConcern: {level: "available"}});
    let cmdPrefSecondaryConcernLocal =
        Object.assign({}, cmdReadPrefSecondary, {readConcern: {level: "local"}});

    let availableReadConcernRes =
        staleMongos.getDB(db).runCommand(cmdPrefSecondaryConcernAvailable);
    test.checkAvailableReadConcernResults(availableReadConcernRes);

    // Secondaries default to 'local' readConcern
    let defaultReadConcernRes = staleMongos.getDB(db).runCommand(cmdReadPrefSecondary);
    test.checkResults(defaultReadConcernRes);

    let localReadConcernRes = staleMongos.getDB(db).runCommand(cmdPrefSecondaryConcernLocal);
    test.checkResults(localReadConcernRes);

    // Build the query to identify the operation in the system profiler.
    let filter = test.command;
    if (test.filter != undefined) {
        filter = test.filter;
    }

    let commandProfile = buildCommandProfile(filter, true /* sharded */);

    if (test.behavior === "unshardedOnly") {
        // Check that neither the donor nor recipient shard secondaries received either request.
        profilerHasZeroMatchingEntriesOrThrow(
            {profileDB: donorShardSecondary.getDB(db), filter: commandProfile});
        profilerHasZeroMatchingEntriesOrThrow(
            {profileDB: recipientShardSecondary.getDB(db), filter: commandProfile});
    } else if (test.behavior === "targetsPrimaryUsesConnectionVersioning") {
        // Check that the recipient shard primary received the request without a shardVersion
        // field and returned success.
        profilerHasSingleMatchingEntryOrThrow({
            profileDB: recipientShardPrimary.getDB(db),
            filter: Object.extend(
                {
                    "command.shardVersion": {"$exists": false},
                    "command.$readPreference": {$exists: false},
                    "command.readConcern.level": "local",
                    "errCode": {"$exists": false},
                },
                commandProfile,
                ),
        });
    } else if (test.behavior === "versioned") {
        // Check that the donor shard secondary received the 'available' read concern
        // request and returned success, despite the mongos' stale routing table.
        profilerHasSingleMatchingEntryOrThrow({
            profileDB: donorShardSecondary.getDB(db),
            filter: Object.extend(
                {
                    "command.shardVersion": {"$exists": true},
                    "command.$readPreference": {"mode": "secondary"},
                    "command.readConcern.level": "available",
                    "errCode": {"$ne": ErrorCodes.StaleConfig},
                },
                commandProfile,
                ),
        });

        // Check that the donor shard secondary then returned stale shardVersion for the request
        // that did not specify read concern, so used the implicit default of local.
        profilerHasSingleMatchingEntryOrThrow({
            profileDB: donorShardSecondary.getDB(db),
            filter: Object.extend(
                {
                    "command.shardVersion": {"$exists": true},
                    "command.$readPreference": {"mode": "secondary"},
                    "$or": [
                        {"command.readConcern": {"$exists": false}},
                        {"command.readConcern.provenance": "implicitDefault"},
                    ],
                    "errCode": ErrorCodes.StaleConfig,
                },
                commandProfile,
                ),
        });

        // Check that the recipient shard secondary received the request with local read concern
        // and returned success, since the previous command refreshed the metadata. Filter on
        // provenance "clientSupplied" to distinguish this from an implicit-default retry that
        // may have also landed on the recipient with the same readConcern.level.
        profilerHasSingleMatchingEntryOrThrow({
            profileDB: recipientShardSecondary.getDB(db),
            filter: Object.extend(
                {
                    "command.shardVersion": {"$exists": true},
                    "command.$readPreference": {"mode": "secondary"},
                    "command.readConcern.level": "local",
                    "command.readConcern.provenance": "clientSupplied",
                    "errCode": {"$ne": ErrorCodes.StaleConfig},
                },
                commandProfile,
                ),
        });
    }

    donorShardPrimary.adminCommand({configureFailPoint: "suspendRangeDeletion", mode: "off"});

    // Clean up the collection by dropping the DB. This also drops all associated indexes and
    // clears the profiler collection.
    // Do this from staleMongos, so staleMongos purges the database entry from its cache.
    assert.commandWorked(staleMongos.getDB(db).runCommand({dropDatabase: 1}));
}

st.stop();
