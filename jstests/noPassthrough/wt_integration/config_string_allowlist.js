/**
 * Tests that WiredTiger configuration strings in commands and startup options may only set
 * allowlisted options, that setting 'wiredTigerDisableSecureConfigStringHandling' to true restores
 * the previous checks, and that options persisted or replicated without the allowlist keep working.
 *
 * @tags: [
 *   requires_persistence,
 *   requires_replication,
 *   requires_wiredtiger,
 * ]
 */
import {ReplSetTest} from "jstests/libs/replsettest.js";

// The checks that predate the allowlist accept these, the allowlist rejects them.
const kDisallowedTableConfig = "dictionary=10";
const kAllowedTableConfig = "block_compressor=zlib";
const kDisallowedEngineConfig = "history_store=(file_max=1GB)";

function wtOptions(configString) {
    return {wiredTiger: {configString: configString}};
}

function setAllowlistEnabled(conn, enabled) {
    assert.commandWorked(
        conn.adminCommand({
            setParameter: 1,
            wiredTigerDisableSecureConfigStringHandling: !enabled,
        }),
    );
}

function testUserCreation(db) {
    jsTest.log.info("User-supplied creation options");

    assert.commandWorked(
        db.createCollection("allowed", {storageEngine: wtOptions(kAllowedTableConfig)}),
    );
    assert.commandWorked(
        db.allowed.createIndex({a: 1}, {storageEngine: wtOptions("prefix_compression=false")}),
    );

    assert.commandFailedWithCode(
        db.createCollection("c1", {storageEngine: wtOptions(kDisallowedTableConfig)}),
        ErrorCodes.IllegalOperation,
    );
    assert.commandFailedWithCode(
        db.createCollection("c2", {
            indexOptionDefaults: {storageEngine: wtOptions(kDisallowedTableConfig)},
        }),
        ErrorCodes.IllegalOperation,
    );
    assert.commandFailedWithCode(
        db.createCollection("c3", {
            idIndex: {
                key: {_id: 1},
                name: "_id_",
                storageEngine: wtOptions(kDisallowedTableConfig),
            },
        }),
        ErrorCodes.IllegalOperation,
    );
    assert.commandFailedWithCode(
        db.allowed.createIndex({b: 1}, {storageEngine: wtOptions(kDisallowedTableConfig)}),
        ErrorCodes.IllegalOperation,
    );

    // Whitespace, quoting and ':' do not get a disallowed option past the allowlist.
    for (const configString of [" dictionary = 10 ", '"dictionary"=10', "dictionary:10"]) {
        assert.commandFailedWithCode(
            db.createCollection("c4", {storageEngine: wtOptions(configString)}),
            ErrorCodes.IllegalOperation,
            configString,
        );
    }

    // The checks that predate the allowlist still run.
    assert.commandFailedWithCode(
        db.createCollection("c5", {storageEngine: wtOptions("type=lsm")}),
        ErrorCodes.IllegalOperation,
    );
    assert.commandFailedWithCode(
        db.createCollection("c6", {storageEngine: wtOptions("not_an_option=1")}),
        ErrorCodes.BadValue,
    );

    // Only supported block compressors are allowed.
    assert.commandWorked(
        db.createCollection("c7", {storageEngine: wtOptions("block_compressor=zstd")}),
    );
    assert.commandFailedWithCode(
        db.createCollection("c8", {storageEngine: wtOptions("block_compressor=lz4")}),
        ErrorCodes.IllegalOperation,
    );
    assert.commandFailedWithCode(
        db.createCollection("c9", {storageEngine: wtOptions("block_compressor=(a=1)")}),
        ErrorCodes.IllegalOperation,
    );
    assert.commandFailedWithCode(
        db.createCollection("c10", {storageEngine: wtOptions("block_compressor=zlib-noraw")}),
        ErrorCodes.IllegalOperation,
    );

    // Long format repeat counts are rejected before WiredTiger expands them.
    assert.commandFailedWithCode(
        db.createCollection("c11", {storageEngine: wtOptions("key_format=2147483648q")}),
        ErrorCodes.IllegalOperation,
    );
    assert.commandFailedWithCode(
        db.allowed.createIndex({e: 1}, {storageEngine: wtOptions("key_format=2147483648q")}),
        ErrorCodes.IllegalOperation,
    );

    for (const name of ["c1", "c2", "c3", "c4", "c5", "c6", "c8", "c9", "c10", "c11"]) {
        assert(!db.getCollectionNames().includes(name), name);
    }
    assert(db.getCollectionNames().includes("c7"));
}

function testApplyOps(conn) {
    jsTest.log.info("User-issued applyOps");

    const db = conn.getDB(jsTestName());
    const ns = jsTestName() + ".$cmd";
    const createOp = (collName, options) => ({
        op: "c",
        ns: ns,
        o: Object.assign({create: collName}, options),
    });
    const disallowed = {storageEngine: wtOptions(kDisallowedTableConfig)};

    for (const [name, options] of [
        ["storageEngine", disallowed],
        [
            "indexOptionDefaults",
            {indexOptionDefaults: {storageEngine: wtOptions(kDisallowedTableConfig)}},
        ],
        [
            "idIndex",
            {
                idIndex: {
                    key: {_id: 1},
                    name: "_id_",
                    storageEngine: wtOptions(kDisallowedTableConfig),
                },
            },
        ],
    ]) {
        assert.commandFailedWithCode(
            db.adminCommand({applyOps: [createOp(name, options)]}),
            ErrorCodes.IllegalOperation,
        );
        assert(!db.getCollectionNames().includes(name), name);
    }

    // A client-supplied application mode and nested applyOps do not bypass the check.
    assert.commandFailedWithCode(
        db.adminCommand({
            applyOps: [createOp("secondaryMode", disallowed)],
            oplogApplicationMode: "Secondary",
        }),
        ErrorCodes.IllegalOperation,
    );
    assert.commandFailedWithCode(
        db.adminCommand({
            applyOps: [{op: "c", ns: ns, o: {applyOps: [createOp("nested", disallowed)]}}],
        }),
        ErrorCodes.IllegalOperation,
    );

    assert.commandWorked(
        db.adminCommand({
            applyOps: [createOp("allowed", {storageEngine: wtOptions(kAllowedTableConfig)})],
        }),
    );
    assert(db.getCollectionNames().includes("allowed"));

    // Disabling the allowlist restores the previous behavior.
    setAllowlistEnabled(conn, false);
    try {
        assert.commandWorked(db.adminCommand({applyOps: [createOp("legacy", disallowed)]}));
    } finally {
        setAllowlistEnabled(conn, true);
    }
    assert(db.getCollectionNames().includes("legacy"));
}

function testTestOnlyKeysRequireTestCommands(conn) {
    jsTest.log.info("Test-only keys require test commands");

    TestData.enableTestCommands = false;
    try {
        const noTestCommands = MongoRunner.runMongod();
        assert.eq(
            false,
            noTestCommands.adminCommand({getParameter: 1, enableTestCommands: 1})
                .enableTestCommands,
        );

        const db = noTestCommands.getDB(jsTestName());
        assert.commandWorked(db.createCollection("testOnlyColl"));
        for (const configString of [
            "split_pct=90",
            "app_metadata=(foo=bar)",
            "allocation_size=4KB",
        ]) {
            assert.commandFailedWithCode(
                db.createCollection("testOnlyCreate", {storageEngine: wtOptions(configString)}),
                ErrorCodes.IllegalOperation,
                configString,
            );
            assert.commandFailedWithCode(
                db.testOnlyColl.createIndex({a: 1}, {storageEngine: wtOptions(configString)}),
                ErrorCodes.IllegalOperation,
                configString,
            );
        }

        for (const configString of ["debug_mode=(table_logging=true)", "log=(file_max=100K)"]) {
            assert.commandFailedWithCode(
                noTestCommands.adminCommand({
                    setParameter: 1,
                    wiredTigerEngineRuntimeConfig: configString,
                }),
                ErrorCodes.IllegalOperation,
                configString,
            );
            assert.commandFailedWithCode(
                noTestCommands.adminCommand({
                    setParameter: 1,
                    spillWiredTigerEngineRuntimeConfig: configString,
                }),
                ErrorCodes.IllegalOperation,
                configString,
            );
        }

        MongoRunner.stopMongod(noTestCommands);

        assert.throws(() =>
            MongoRunner.runMongod({wiredTigerCollectionConfigString: "split_pct=90"}),
        );
        assert.throws(() => MongoRunner.runMongod({wiredTigerIndexConfigString: "split_pct=90"}));
        assert.throws(() =>
            MongoRunner.runMongod({
                wiredTigerEngineConfigString: "debug_mode=(table_logging=true)",
            }),
        );
    } finally {
        TestData.enableTestCommands = true;
    }

    // The same key is accepted when test commands are enabled.
    assert.commandWorked(
        conn
            .getDB(jsTestName())
            .createCollection("testOnlyAllowed", {storageEngine: wtOptions("split_pct=90")}),
    );
}

function testRuntimeReconfigure(conn) {
    jsTest.log.info("Runtime engine reconfiguration");

    assert.commandWorked(
        conn.adminCommand({setParameter: 1, wiredTigerEngineRuntimeConfig: "cache_size=300M"}),
    );
    assert.commandFailedWithCode(
        conn.adminCommand({
            setParameter: 1,
            wiredTigerEngineRuntimeConfig: kDisallowedEngineConfig,
        }),
        ErrorCodes.IllegalOperation,
    );
    assert.commandWorked(
        conn.adminCommand({
            setParameter: 1,
            spillWiredTigerEngineRuntimeConfig: "eviction_target=81",
        }),
    );
    assert.commandFailedWithCode(
        conn.adminCommand({
            setParameter: 1,
            spillWiredTigerEngineRuntimeConfig: kDisallowedEngineConfig,
        }),
        ErrorCodes.IllegalOperation,
    );
    assert.commandFailedWithCode(
        conn.adminCommand({
            setParameter: 1,
            wiredTigerEngineRuntimeConfig:
                "eviction=(threads_max=4,app_eviction_min_cache_fill_ratio=10)",
        }),
        ErrorCodes.IllegalOperation,
    );
    // WiredTiger does not validate the nested grammar of string-typed options, so this is rejected
    // by the allowlist's parser instead of aborting the server.
    assert.commandFailedWithCode(
        conn.adminCommand({
            setParameter: 1,
            wiredTigerEngineRuntimeConfig:
                "builtin_extension_config=(zlib=(compression_level=2=3))",
        }),
        ErrorCodes.BadValue,
    );
    assert.commandWorked(conn.adminCommand({ping: 1}));

    // These parameters call WT_CONNECTION::reconfigure directly and skip the allowlist.
    assert.commandWorked(conn.adminCommand({setParameter: 1, wiredTigerEvictionThreadsMax: 6}));
    assert.commandWorked(conn.adminCommand({setParameter: 1, wiredTigerEvictionThreadsMin: 2}));
    assert.commandWorked(
        conn.adminCommand({setParameter: 1, logComponentVerbosity: {storage: {wt: 1}}}),
    );
    assert.commandWorked(
        conn.adminCommand({setParameter: 1, logComponentVerbosity: {storage: {wt: 0}}}),
    );

    setAllowlistEnabled(conn, false);
    assert.commandWorked(
        conn.adminCommand({
            setParameter: 1,
            wiredTigerEngineRuntimeConfig: kDisallowedEngineConfig,
        }),
    );
    setAllowlistEnabled(conn, true);
}

function testDisabledAllowlistAndPersistedOptions() {
    jsTest.log.info("Disabling the allowlist, and options persisted while it was disabled");

    const conn = MongoRunner.runMongod();
    let db = conn.getDB(jsTestName());

    setAllowlistEnabled(conn, false);
    assert.commandWorked(
        db.createCollection("legacy", {storageEngine: wtOptions(kDisallowedTableConfig)}),
    );
    assert.commandWorked(
        db.createCollection("legacyDefaults", {
            indexOptionDefaults: {storageEngine: wtOptions(kDisallowedTableConfig)},
        }),
    );
    assert.commandWorked(
        db.legacy.createIndex({a: 1}, {storageEngine: wtOptions(kDisallowedTableConfig)}),
    );
    setAllowlistEnabled(conn, true);

    // The new index picks up the disallowed option from the persisted 'indexOptionDefaults'.
    assert.commandWorked(db.legacyDefaults.createIndex({a: 1}));
    assert.commandWorked(db.legacy.createIndex({b: 1}));
    assert.commandWorked(db.legacy.insert({a: 1, b: 1}));

    // Restarting loads the same options from the catalog.
    MongoRunner.stopMongod(conn);
    const restarted = MongoRunner.runMongod({dbpath: conn.dbpath, noCleanData: true});
    db = restarted.getDB(jsTestName());
    assert.eq(1, db.legacy.find().itcount());
    assert.commandWorked(db.legacyDefaults.createIndex({b: 1}));
    assert.commandWorked(db.runCommand({validate: "legacy"}));
    MongoRunner.stopMongod(restarted);
}

function testStartupOptions() {
    jsTest.log.info("Startup configuration strings");

    assert.throws(() =>
        MongoRunner.runMongod({wiredTigerEngineConfigString: kDisallowedEngineConfig}),
    );
    assert.throws(() =>
        MongoRunner.runMongod({
            wiredTigerEngineConfigString: "builtin_extension_config=(zlib=(compression_level=2=3))",
        }),
    );
    assert.throws(() =>
        MongoRunner.runMongod({wiredTigerCollectionConfigString: kDisallowedTableConfig}),
    );
    assert.throws(() =>
        MongoRunner.runMongod({wiredTigerIndexConfigString: kDisallowedTableConfig}),
    );
    assert.throws(() =>
        MongoRunner.runMongod({
            setParameter: {spillWiredTigerEngineConfig: kDisallowedEngineConfig},
        }),
    );

    // Table values are checked in startup config strings too.
    assert.throws(() =>
        MongoRunner.runMongod({wiredTigerCollectionConfigString: "block_compressor=lz4"}),
    );
    assert.throws(() =>
        MongoRunner.runMongod({
            wiredTigerCollectionConfigString: "block_compressor=zlib-noraw",
        }),
    );
    assert.throws(() => MongoRunner.runMongod({wiredTigerCollectionConfigString: "type=lsm"}));
    assert.throws(() => MongoRunner.runMongod({wiredTigerCollectionConfigString: 'type="file"'}));
    assert.throws(() => MongoRunner.runMongod({wiredTigerIndexConfigString: "type=lsm"}));

    let conn = MongoRunner.runMongod({
        wiredTigerCollectionConfigString: "block_compressor=zstd",
    });
    MongoRunner.stopMongod(conn);

    conn = MongoRunner.runMongod({wiredTigerEngineConfigString: "cache_size=300M"});
    MongoRunner.stopMongod(conn);

    conn = MongoRunner.runMongod({
        wiredTigerEngineConfigString: "log=(compressor=zstd),statistics_log=(wait=10)",
    });
    MongoRunner.stopMongod(conn);

    conn = MongoRunner.runMongod({
        wiredTigerEngineConfigString: kDisallowedEngineConfig,
        wiredTigerCollectionConfigString: kDisallowedTableConfig,
        setParameter: {wiredTigerDisableSecureConfigStringHandling: true},
    });
    MongoRunner.stopMongod(conn);
}

function testReplication() {
    jsTest.log.info("Options replicated from a primary that does not enforce the allowlist");

    const rst = new ReplSetTest({nodes: 2});
    rst.startSet();
    rst.initiate();

    const primary = rst.getPrimary();
    const db = primary.getDB(jsTestName());

    setAllowlistEnabled(primary, false);
    assert.commandWorked(
        db.createCollection("legacy", {storageEngine: wtOptions(kDisallowedTableConfig)}),
    );
    assert.commandWorked(
        db.legacy.createIndex({a: 1}, {storageEngine: wtOptions(kDisallowedTableConfig)}),
    );
    setAllowlistEnabled(primary, true);
    assert.commandWorked(db.legacy.insert({a: 1}, {writeConcern: {w: 2}}));

    // Initial sync a new node that has the allowlist enabled.
    rst.add({rsConfig: {priority: 0, votes: 0}});
    rst.reInitiate();
    rst.awaitSecondaryNodes();
    rst.awaitReplication();

    const secondaries = rst.getSecondaries();
    assert.eq(2, secondaries.length);
    for (const node of secondaries) {
        node.setSecondaryOk();
        const coll = node.getDB(jsTestName()).legacy;
        assert.eq(1, coll.find().itcount(), node.host);
        assert.eq(2, coll.getIndexes().length, node.host);
    }

    rst.stopSet();
}

const conn = MongoRunner.runMongod();
testUserCreation(conn.getDB(jsTestName()));
testApplyOps(conn);
testTestOnlyKeysRequireTestCommands(conn);
testRuntimeReconfigure(conn);
MongoRunner.stopMongod(conn);

testDisabledAllowlistAndPersistedOptions();
testStartupOptions();
testReplication();
