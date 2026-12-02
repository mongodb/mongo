/**
 * Verifies that MoveChunkCommand produces the correct V2 change stream events
 * (normal + system) when draining all chunks off the primary shard.
 *
 * Four scenarios (range × empty/non-empty, hashed × empty/non-empty):
 *   - Empty collection: shard → moveChunk (inserts internally) → unshard
 *   - Non-empty collection: insert → shard → moveChunk → unshard
 *
 * @tags: [
 *   assumes_balancer_off,
 *   does_not_support_stepdowns,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   requires_fcv_90,
 *   requires_sharding,
 *   uses_change_streams,
 * ]
 */
import {
    CreateDatabaseCommand,
    CreateIndexCommand,
    InsertDocCommand,
    ShardCollectionCommand,
    MoveChunkCommand,
    UnshardCollectionCommand,
    getShardKeySpec,
    ShardingType,
} from "jstests/libs/util/change_stream/change_stream_commands.js";
import {FSMTestDriver} from "jstests/libs/util/change_stream/change_stream_fsm_test_driver.js";
import {ChangeStreamTest, ChangeStreamWatchMode} from "jstests/libs/query/change_stream_util.js";
import {describe, it, before, after} from "jstests/libs/mochalite.js";

const ignoredEventTypes = [
    "createIndexes",
    "dropIndexes",
    "startIndexBuild",
    "commitIndexBuild",
    // Not exercised by this test; upconverted under whole-db/cluster passthrough, which picks up
    // unrelated internal transactions from resharding's temp collections.
    "endOfTransaction",
];

function buildCommands({dbName, collName, shards, shardingType, nonEmpty}) {
    const shardKey = getShardKeySpec(shardingType);
    const commands = [];
    let ctx = {exists: false, nonEmpty: false, shardKeySpec: null, isUnsplittable: false};

    commands.push(new CreateDatabaseCommand({dbName, shardSet: shards}));

    if (nonEmpty) {
        commands.push(new InsertDocCommand({dbName, collName, collectionCtx: ctx}));
        ctx = {exists: true, nonEmpty: true, shardKeySpec: null, isUnsplittable: false};
        commands.push(
            new CreateIndexCommand({dbName, collName, shardSet: shards, indexSpec: shardKey}),
        );
    }

    commands.push(
        new ShardCollectionCommand({
            dbName,
            collName,
            shardSet: shards,
            collectionCtx: ctx,
            shardKey,
        }),
    );

    const shardedCtx = {exists: true, nonEmpty, shardKeySpec: shardKey, isUnsplittable: false};
    commands.push(
        new MoveChunkCommand({dbName, collName, shardSet: shards, collectionCtx: shardedCtx}),
    );
    commands.push(
        new UnshardCollectionCommand({
            dbName,
            collName,
            shardSet: shards,
            collectionCtx: shardedCtx,
        }),
    );

    return commands;
}

function runMoveChunkTest({
    mongos,
    shards,
    dbName,
    collName,
    shardingType,
    nonEmpty,
    expectedTypes,
}) {
    const db = mongos.getDB(dbName);
    assert.commandWorked(db.dropDatabase());

    const csTest = new ChangeStreamTest(db);
    let cursor = csTest.startWatchingChanges({
        pipeline: [
            {$changeStream: {version: "v2", showExpandedEvents: true, showSystemEvents: true}},
            {$match: {operationType: {$nin: ignoredEventTypes}}},
        ],
        collection: collName,
        aggregateOptions: {cursor: {batchSize: 0}},
    });

    const commands = buildCommands({dbName, collName, shards, shardingType, nonEmpty});
    for (const cmd of commands) {
        cmd.execute(mongos);
    }

    const events = csTest.getNextChanges(cursor, expectedTypes.length, false);
    const actualTypes = events.map((e) => e.operationType);
    jsTest.log.info("Collected events", {shardingType, nonEmpty, types: actualTypes});

    assert.eq(
        actualTypes,
        expectedTypes,
        `Event mismatch for ${shardingType} (nonEmpty=${nonEmpty})`,
    );
    csTest.assertNoChange(cursor);

    csTest.cleanUp();
}

describe("MoveChunk System Events (v2)", function () {
    const dbName = "test_move_chunk_events";
    const collName = "coll";

    before(function () {
        Random.setRandomSeed();
        // setupShardedCluster() leaves the balancer stopped.
        this.driver = new FSMTestDriver({testName: "move_chunk_events"});
        this.driver.setupShardedCluster({});
        this.shards = this.driver.getShards();
    });

    after(function () {
        this.driver.conn().getDB(dbName).dropDatabase();
        this.driver.teardown();
    });

    // MoveChunkCommand inserts 4 initial docs (max(shards+1, numDocs)), moves chunks
    // (system events interleaved), then inserts 1 interleaved doc after the first move.
    // UnshardCollectionCommand follows.
    //
    // Range and hashed non-empty share the same event pattern; only the collection setup
    // prefix differs (empty starts with create+shardCollection; non-empty adds 1 insert
    // before shardCollection).
    // Hashed empty is different because pre-splitting distributes chunks at creation,
    // leaving the donor with fewer chunks to drain.
    const emptyPrefix = ["create", "shardCollection"];
    const nonEmptyPrefix = ["create", "insert", "shardCollection"];

    const defaultMoveAndUnshard = [
        "insert",
        "insert",
        "insert",
        "insert",
        "moveChunk",
        "insert",
        "moveChunk",
        "migrateLastChunkFromShard",
        "moveChunk",
        "reshardBlockingWrites",
        "reshardBlockingWrites",
        "reshardCollection",
    ];

    const hashedEmptyMoveAndUnshard = [
        "insert",
        "insert",
        "insert",
        "insert",
        "migrateLastChunkFromShard",
        "moveChunk",
        "insert",
        "reshardBlockingWrites",
        "reshardBlockingWrites",
        "reshardCollection",
    ];

    it("range, empty collection", function () {
        runMoveChunkTest({
            mongos: this.driver.conn(),
            shards: this.shards,
            dbName,
            collName,
            shardingType: ShardingType.RANGE,
            nonEmpty: false,
            expectedTypes: [...emptyPrefix, ...defaultMoveAndUnshard],
        });
    });

    it("range, non-empty collection", function () {
        runMoveChunkTest({
            mongos: this.driver.conn(),
            shards: this.shards,
            dbName,
            collName,
            shardingType: ShardingType.RANGE,
            nonEmpty: true,
            expectedTypes: [...nonEmptyPrefix, ...defaultMoveAndUnshard],
        });
    });

    it("hashed, empty collection", function () {
        runMoveChunkTest({
            mongos: this.driver.conn(),
            shards: this.shards,
            dbName,
            collName,
            shardingType: ShardingType.HASHED,
            nonEmpty: false,
            expectedTypes: [...emptyPrefix, ...hashedEmptyMoveAndUnshard],
        });
    });

    it("hashed, non-empty collection", function () {
        runMoveChunkTest({
            mongos: this.driver.conn(),
            shards: this.shards,
            dbName,
            collName,
            shardingType: ShardingType.HASHED,
            nonEmpty: true,
            expectedTypes: [...nonEmptyPrefix, ...defaultMoveAndUnshard],
        });
    });
});
