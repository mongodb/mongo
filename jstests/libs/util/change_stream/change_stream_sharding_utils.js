/**
 * Sharding-specific pack for the change stream FSM tests, on top of
 * FSMTestDriver: the walk generation for the sharding DDL model, the
 * per-writer/watch-mode prediction scopes, and the shard-removal helper for
 * the ignoreRemovedShards variants.
 *
 * The tests follow the EOT test shape: FSMTestDriver for the cluster/writer/
 * reader lifecycle and d.verify() for the verification; this module only
 * carries what is genuinely sharding-specific.
 */
import {State} from "jstests/libs/util/change_stream/change_stream_sharding_state.js";
import {ChangeEventMatcher} from "jstests/libs/util/change_stream/change_stream_event.js";
import {SingleChangeStreamMatcher} from "jstests/libs/util/change_stream/change_stream_matcher.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {ReaderSpecBuilder} from "jstests/libs/util/change_stream/change_stream_reader_spec_builder.js";
import {ChangeStreamReadingMode} from "jstests/libs/util/change_stream/change_stream_reader.js";
import {
    ChangeStreamWatchMode,
    fromStringToWatchMode,
} from "jstests/libs/query/change_stream_util.js";

// Default test database and collection names.
const TEST_DB = "test_cs";
const TEST_DB_2 = "test_cs_2";
const TEST_COLL = "test_coll_fsm";
const TEST_COLL_2 = "test_coll_fsm_2";

// Random seed for the entire test run, logged for reproducibility.
// Override with `--shellSeed=<n>` (resmoke) to reproduce a previous run.
const TEST_SEED =
    typeof TestData !== "undefined" && Number.isFinite(TestData.seed) ? TestData.seed : Date.now();

jsTest.log.info(`FSM sharding tests: using seed ${TEST_SEED} (reproduce with --shellSeed)`);

/**
 * Operation types to filter out before comparison.
 * These events have unpredictable behavior in multi-shard clusters:
 * - createIndexes: Emitted per-shard, count depends on shard distribution
 * - dropIndexes: Emitted per-shard, count depends on shard distribution
 * - modify: Emitted when collection metadata changes during FCV transitions
 *   triggered by the BackgroundMutator (flipFCV op).
 */
const kExcludedOperationTypes = ["createIndexes", "dropIndexes", "modify"];

/**
 * The writer configuration for a start state, under a given watch mode.
 *
 * The readers watch a single scope (TEST_DB.TEST_COLL), so the second writer's namespace is
 * deliberately out of scope: its walk is not verified, it acts as an isolation foil — the
 * verifier fails if any of its events leak into the watched stream.
 *
 * @param {number} startState - Initial FSM state (e.g. State.DATABASE_ABSENT).
 * @param {number} watchMode - ChangeStreamWatchMode value for the readers.
 * @returns {Array<{dbName, collName, startState}>} writers ready for the driver.
 */
function resolveWatchConfig(startState, watchMode) {
    const writers = [{dbName: TEST_DB, collName: TEST_COLL, startState}];

    if (startState === State.DATABASE_ABSENT || watchMode === ChangeStreamWatchMode.kCluster) {
        // Cross-db writer: tests isolation for collection/database readers,
        // and interleaving for cluster readers.
        writers.push({dbName: TEST_DB_2, collName: TEST_COLL, startState});
    } else {
        // Same-db, different collection: tests interleaving within a database.
        writers.push({dbName: TEST_DB, collName: TEST_COLL_2, startState});
    }

    return writers;
}

/**
 * The world spec for a writer set: one db-only entry (ns.coll === null) per
 * database that starts non-absent. FSMTestDriver materializes it (drop +
 * enableSharding, see _materializeFixture), so the walk starts on a cluster whose
 * databases already exist — the walk itself creates the collections.
 */
function worldSpecFor(writerDefs) {
    const dbs = new Set();
    const world = [];
    for (const w of writerDefs) {
        const startState = w.startState ?? State.DATABASE_PRESENT_COLLECTION_ABSENT;
        if (startState !== State.DATABASE_ABSENT && !dbs.has(w.dbName)) {
            dbs.add(w.dbName);
            world.push({ns: {db: w.dbName, coll: null}});
        }
    }
    return world;
}

// The watch mode and batch size of every FSM run, from the matrix suite overrides.
const kWatchMode = fromStringToWatchMode(TestData.watchMode || "collection");
const kBatchSize = TestData.batchSize || undefined;

/**
 * A reader over the FSM tests' scope (TestData.watchMode on TEST_DB/TEST_COLL), with the
 * suite's batch size and the sharding event exclusions. Only the reading flavor and the
 * variant deltas (version, ignoreRemovedShards) differ between the tests below.
 */
function buildReaderSpec({
    instanceName,
    readingFlavor = ChangeStreamReadingMode.kContinuous,
    ...delta
}) {
    return new ReaderSpecBuilder({
        watchMode: kWatchMode,
        dbName: TEST_DB,
        collName: TEST_COLL,
        readingFlavor,
    }).build({
        instanceName,
        excludeOperationTypes: kExcludedOperationTypes,
        batchSize: kBatchSize,
        ...delta,
    });
}

// The readers the FSM tests select between. Instance names are canonical across tests:
// every it() owns its own cluster (and so its own Connector control database).
const kContinuousReaderSpec = buildReaderSpec({instanceName: "reader_cont"});
const kFoarReaderSpec = buildReaderSpec({
    instanceName: "reader_foar",
    readingFlavor: ChangeStreamReadingMode.kFetchOneAndResume,
});
const kPbrtReaderSpec = buildReaderSpec({
    instanceName: "reader_pbrt",
    readingFlavor: ChangeStreamReadingMode.kFetchOneAndResumeFromPbrt,
});

// ignoreRemovedShards variants: events held only by the removed shard may be lost, so the
// drain flavors stop on an empty batch instead of an expected count, and verification
// tolerates skips.
const kIrsContinuousReaderSpec = buildReaderSpec({
    instanceName: "reader_irs_cont",
    readingFlavor: ChangeStreamReadingMode.kReadUntilDone,
    version: "v2",
    ignoreRemovedShards: true,
});
const kIrsFoarReaderSpec = buildReaderSpec({
    instanceName: "reader_irs_foar",
    readingFlavor: ChangeStreamReadingMode.kFetchOneAndResumeUntilDone,
    version: "v2",
    ignoreRemovedShards: true,
});

// Versioned continuous readers, for the comparison test.
const kV1ReaderSpec = buildReaderSpec({instanceName: "reader_v1", version: "v1"});
const kV2ReaderSpec = buildReaderSpec({instanceName: "reader_v2", version: "v2"});
const kIrsV2ReaderSpec = buildReaderSpec({
    instanceName: "reader_irs",
    version: "v2",
    ignoreRemovedShards: true,
});

// ---------------------------------------------------------------------------------------
// Legacy helpers, kept for the change stream tests that are not migrated onto FSMTestDriver
// yet. New tests should use FSMTestDriver instead.
// ---------------------------------------------------------------------------------------

function createShardingTest(
    mongos = 1,
    shards = 3,
    rsNodes = 1,
    configShard = false,
    mongosOptions = {},
) {
    const stOptions = {
        shards: shards,
        mongos: mongos,
        configShard: configShard,
        rs: {
            nodes: rsNodes,
            setParameter: {
                writePeriodicNoops: true,
                periodicNoopIntervalSecs: 1,
            },
        },
        other: {
            enableBalancer: false,
            configOptions: {
                setParameter: {
                    writePeriodicNoops: true,
                    periodicNoopIntervalSecs: 1,
                },
            },
        },
        ...mongosOptions,
    };
    if (!configShard) {
        stOptions.config = 1;
    }
    return new ShardingTest(stOptions);
}

function createMatcher(expectedEvents) {
    return new SingleChangeStreamMatcher(
        expectedEvents.map((e) => new ChangeEventMatcher(e.event, e.cursorClosed)),
    );
}

function runTeardownSteps(...steps) {
    const errors = [];
    for (const step of steps) {
        try {
            step();
        } catch (e) {
            errors.push(e);
        }
    }
    if (errors.length > 0) {
        throw new Error(
            `Teardown encountered ${errors.length} error(s):\n` +
                errors.map((e) => e.toString()).join("\n"),
        );
    }
}

export {
    createMatcher,
    createShardingTest,
    kContinuousReaderSpec,
    kExcludedOperationTypes,
    kFoarReaderSpec,
    kIrsContinuousReaderSpec,
    kIrsFoarReaderSpec,
    kIrsV2ReaderSpec,
    kPbrtReaderSpec,
    kV1ReaderSpec,
    kV2ReaderSpec,
    resolveWatchConfig,
    TEST_COLL,
    TEST_COLL_2,
    TEST_DB,
    TEST_DB_2,
    TEST_SEED,
    runTeardownSteps,
    worldSpecFor,
};
