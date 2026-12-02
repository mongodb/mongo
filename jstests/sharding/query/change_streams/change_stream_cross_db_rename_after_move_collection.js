/**
 * Verifies that a cross-DB rename immediately following moveCollection on an untracked collection
 * produces exactly one 'drop' change stream event. Before the fix, a second phantom 'drop' was
 * emitted because the donor shard's source drop in renameCollectionAcrossDatabases did not honour
 * the markFromMigrate flag set by the rename coordinator.
 *
 * Uses the Writer/ChangeStreamReader/Verifier framework so that:
 * - expected events are derived from getChangeEvents() on each Command object,
 * - the SingleChangeStreamMatcher enforces the exact ordered sequence, and
 * - an extra 'drop' (the bug) would cause an immediate mismatch failure.
 *
 * @tags: [
 *   assumes_balancer_off,
 *   does_not_support_stepdowns,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   multiversion_incompatible,
 *   requires_fcv_90,
 *   requires_sharding,
 *   uses_change_streams,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ChangeStreamWatchMode} from "jstests/libs/query/change_stream_util.js";
import {
    CreateDatabaseCommand,
    CreateUntrackedCollectionCommand,
    InsertDocCommand,
    MoveCollectionCommand,
    RenameToNonExistentDifferentDbCommand,
} from "jstests/libs/util/change_stream/change_stream_commands.js";
import {ChangeStreamReadingMode} from "jstests/libs/util/change_stream/change_stream_reader.js";
import {Writer} from "jstests/libs/util/change_stream/change_stream_writer.js";
import {FSMTestDriver} from "jstests/libs/util/change_stream/change_stream_fsm_test_driver.js";
import {SingleReaderVerificationTestCase} from "jstests/libs/util/change_stream/change_stream_verifier.js";

describe("change stream cross-db rename after moveCollection", function () {
    let driver, shards;

    before(function () {
        driver = new FSMTestDriver({testName: "cross_db_rename_after_move_collection"});
        driver.setupShardedCluster({shards: 2});
        shards = driver.getShards();
    });

    after(function () {
        driver?.teardown();
    });

    it("emits exactly one drop event", function () {
        const dbName = jsTestName();
        const collName = "coll";
        const watchMode = ChangeStreamWatchMode.kDb;

        new CreateDatabaseCommand({
            dbName,
            shardSet: shards,
            primaryShard: shards[0]._id,
        }).execute(driver.conn());

        // Fixed command sequence: create → insert → moveCollection → cross-DB rename.
        // getChangeEvents(kDb) for each yields: create, insert, reshardCollection, drop.
        // An extra 'drop' (the pre-fix bug) would cause a mismatch in the Verifier.
        const commands = [
            new CreateUntrackedCollectionCommand({dbName, collName}),
            new InsertDocCommand({dbName, collName, collectionCtx: {exists: true}}),
            new MoveCollectionCommand({
                dbName,
                collName,
                shardSet: shards,
                collectionCtx: {exists: true, isUnsplittable: false},
            }),
            new RenameToNonExistentDifferentDbCommand({
                dbName,
                collName,
                shardSet: shards,
                collectionCtx: {exists: true},
                dropAfterRename: true,
            }),
        ];

        const writerSpec = {instanceName: `writer_cross_db_rename_${dbName}`, commands, seed: 0};
        const readerConfig = {
            instanceName: `reader_cross_db_rename_${dbName}`,
            watchMode,
            dbName,
            collName,
            readingMode: ChangeStreamReadingMode.kContinuous,
            excludeOperationTypes: ["createIndexes", "dropIndexes", "modify"],
        };

        driver.startWriter(writerSpec);
        Writer.joinAll();
        driver.startReader(readerConfig, [writerSpec]);
        driver.verify([new SingleReaderVerificationTestCase(readerConfig.instanceName)], {
            writerSpecs: [writerSpec],
        });
    });
});
