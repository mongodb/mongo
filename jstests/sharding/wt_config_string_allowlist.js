/**
 * Tests that creating a collection through a router checks WiredTiger configuration strings against
 * the allowlist, and that chunk migration and resharding still copy options that the allowlist
 * would reject.
 *
 * @tags: [
 *   multiversion_incompatible,
 *   requires_wiredtiger,
 * ]
 */
// ShardingTest is a global on this branch (jstests/libs/shardingtest.js does not exist).

const kDisallowedTableConfig = "dictionary=10";

function wtOptions(configString) {
    return {wiredTiger: {configString: configString}};
}

function setAllowlistEnabledOnShards(st, enabled) {
    st.forEachConnection((conn) => {
        assert.commandWorked(
            conn.adminCommand({
                setParameter: 1,
                wiredTigerDisableSecureConfigStringHandling: !enabled,
            }),
        );
    });
}

const st = new ShardingTest({mongos: 1, shards: 2});
const dbName = jsTestName();
const db = st.s.getDB(dbName);
assert.commandWorked(
    st.s.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}));

jsTestLog("User-supplied options are checked when creating through the router");
assert.commandFailedWithCode(
    db.createCollection("untracked", {storageEngine: wtOptions(kDisallowedTableConfig)}),
    ErrorCodes.IllegalOperation,
);
assert.commandWorked(db.createCollection("sharded"));
assert.commandFailedWithCode(
    db.sharded.createIndex({a: 1}, {storageEngine: wtOptions(kDisallowedTableConfig)}),
    ErrorCodes.IllegalOperation,
);
assert.commandFailedWithCode(
    db.createCollection("defaults", {
        indexOptionDefaults: {storageEngine: wtOptions(kDisallowedTableConfig)},
    }),
    ErrorCodes.IllegalOperation,
);

jsTestLog("Migrate and reshard a collection created with the allowlist disabled");
setAllowlistEnabledOnShards(st, false);
assert.commandWorked(
    db.createCollection("legacy", {storageEngine: wtOptions(kDisallowedTableConfig)}));
assert.commandWorked(
    db.legacy.createIndex({x: 1}, {storageEngine: wtOptions(kDisallowedTableConfig)}));
setAllowlistEnabledOnShards(st, true);

for (let i = 0; i < 20; ++i) {
    assert.commandWorked(db.legacy.insert({_id: i, x: i, y: i}));
}

// Chunk migration creates the collection and its indexes on the recipient from the donor's options.
assert.commandWorked(st.s.adminCommand({shardCollection: dbName + ".legacy", key: {x: 1}}));
assert.commandWorked(st.s.adminCommand({split: dbName + ".legacy", middle: {x: 10}}));
assert.commandWorked(
    st.s.adminCommand({
        moveChunk: dbName + ".legacy",
        find: {x: 10},
        to: st.shard1.shardName,
        _waitForDelete: true,
    }),
);
assert.eq(20, db.legacy.find().itcount());

// Resharding creates a temporary collection on every recipient from the original's options.
assert.commandWorked(
    st.s.adminCommand({reshardCollection: dbName + ".legacy", key: {y: 1}, numInitialChunks: 2}));
assert.eq(20, db.legacy.find().itcount());

st.stop();
