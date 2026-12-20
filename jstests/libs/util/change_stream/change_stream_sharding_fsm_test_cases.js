/**
 * Shared bodies for the sharded change stream FSM fetch-and-resume and resume test cases.
 *
 * Each case is invoked from its own test file so that resmoke gives it a separate timeout.
 */
import {FSMTestDriver} from "jstests/libs/util/change_stream/change_stream_fsm_test_driver.js";
import {ShardingCommandGenerator} from "jstests/libs/util/change_stream/change_stream_sharding_command_generator.js";
import {ShardingCommandGeneratorParams} from "jstests/libs/util/change_stream/change_stream_sharding_command_generator_params.js";
import {ShardedCollectionTestModel as CollectionTestModel} from "jstests/libs/util/change_stream/change_stream_sharding_test_model.js";
import {
    kContinuousReaderSpec,
    kFoarReaderSpec,
    kIrsContinuousReaderSpec,
    kIrsFoarReaderSpec,
    kPbrtReaderSpec,
    resolveWatchConfig,
    TEST_SEED,
    worldSpecFor,
} from "jstests/libs/util/change_stream/change_stream_sharding_utils.js";
import {
    PrefixReadTestCase,
    SequentialPairwiseFetchingTestCase,
    SingleReaderVerificationTestCase,
} from "jstests/libs/util/change_stream/change_stream_verifier.js";
import {WriterSpecBuilder} from "jstests/libs/util/change_stream/change_stream_writer_spec_builder.js";
import {fromStringToWatchMode} from "jstests/libs/query/change_stream_util.js";
import {afterEach, beforeEach, describe, it} from "jstests/libs/mochalite.js";

export function runFetchAndResumeTestCase(startState, label) {
    // TODO: SERVER-140703 Fix IRS mode and resumability.
    const ignoreRemovedShards = TestData.ignoreRemovedShards || false;
    if (ignoreRemovedShards) {
        quit();
    }

    describe(`Change Stream Sharding FSM Fetch-One-And-Resume`, function () {
        const watchMode = fromStringToWatchMode(TestData.watchMode || "collection");
        const writers = resolveWatchConfig(startState, watchMode);

        let driver;

        beforeEach(function () {
            driver = new FSMTestDriver({testName: `fetch_and_resume_${label}`});
            driver.setupShardedCluster({
                shards: 3,
                nodesPerShard: 1,
                mongos: 1,
                configShard: TestData.configShard || false,
                colls: worldSpecFor(writers),
            });
        });

        afterEach(function () {
            driver?.teardown();
        });

        it(`${label}`, function () {
            const wsb = new WriterSpecBuilder({
                testName: label,
                seed: TEST_SEED,
                generator: new ShardingCommandGenerator(TEST_SEED),
            });
            const writerSpecs = writers.map((w) =>
                wsb.build(
                    new CollectionTestModel(startState),
                    new ShardingCommandGeneratorParams(w.dbName, w.collName, driver.getShards()),
                ),
            );

            // Non-IRS readers read concurrently with the writers, under the background
            // mutator when the suite enables it. IRS must finish the writers before the
            // shard removal, so its drain reader starts below, after the removal.
            driver.withBackgroundMutator(
                () => {
                    writerSpecs.forEach((ws) => driver.startWriter(ws));
                    if (!ignoreRemovedShards) {
                        driver.startReader(kContinuousReaderSpec, writerSpecs);
                        driver.startReader(kFoarReaderSpec, writerSpecs);
                        driver.startReader(kPbrtReaderSpec, writerSpecs);
                    }
                    driver.joinAll();
                },
                {seed: TEST_SEED},
            );

            if (ignoreRemovedShards) {
                // All expected events are generated before the shard leaves.
                driver.removeRandomShard();

                // Drain readers stop on an empty batch, not on an expected count.
                driver.startReader(kIrsFoarReaderSpec, null);
                driver.joinAll();
                driver.verify(
                    [
                        new SingleReaderVerificationTestCase(kIrsFoarReaderSpec.instanceName, {
                            allowSkips: true,
                        }),
                    ],
                    {writerSpecs},
                );
            } else {
                driver.verify(
                    [
                        new SequentialPairwiseFetchingTestCase(
                            kContinuousReaderSpec.instanceName,
                            kFoarReaderSpec.instanceName,
                        ),
                        new SequentialPairwiseFetchingTestCase(
                            kContinuousReaderSpec.instanceName,
                            kPbrtReaderSpec.instanceName,
                        ),
                    ],
                    {writerSpecs},
                );
            }
        });
    });
}

export function runResumeTestCase(startState, label) {
    describe(`Change Stream Sharding FSM Resume`, function () {
        const watchMode = fromStringToWatchMode(TestData.watchMode || "collection");
        const writers = resolveWatchConfig(startState, watchMode);
        const ignoreRemovedShards = TestData.ignoreRemovedShards || false;

        const readerSpec = ignoreRemovedShards ? kIrsContinuousReaderSpec : kContinuousReaderSpec;

        let driver;

        beforeEach(function () {
            driver = new FSMTestDriver({testName: `resume_${label}`});
            driver.setupShardedCluster({
                shards: 3,
                nodesPerShard: 1,
                mongos: 1,
                configShard: TestData.configShard || false,
                colls: worldSpecFor(writers),
            });
        });

        afterEach(function () {
            driver?.teardown();
        });

        it(`${label}`, function () {
            const wsb = new WriterSpecBuilder({
                testName: label,
                seed: TEST_SEED,
                generator: new ShardingCommandGenerator(TEST_SEED),
            });
            const writerSpecs = writers.map((w) =>
                wsb.build(
                    new CollectionTestModel(startState),
                    new ShardingCommandGeneratorParams(w.dbName, w.collName, driver.getShards()),
                ),
            );

            // Non-IRS readers read concurrently with the writers, under the background
            // mutator when the suite enables it. IRS must finish the writers before the
            // shard removal, so its drain reader starts below, after the removal.
            driver.withBackgroundMutator(
                () => {
                    writerSpecs.forEach((ws) => driver.startWriter(ws));
                    if (!ignoreRemovedShards) {
                        driver.startReader(readerSpec, writerSpecs);
                    }
                    driver.joinAll();
                },
                {seed: TEST_SEED},
            );

            if (ignoreRemovedShards) {
                // All expected events are generated before the shard leaves.
                driver.removeRandomShard();
                // Drain readers stop on an empty batch, not on an expected count.
                driver.startReader(readerSpec, null);
                driver.joinAll();
            }
            driver.verify(
                [
                    new PrefixReadTestCase(readerSpec.instanceName, 3, {
                        allowSkips: ignoreRemovedShards,
                    }),
                ],
                {writerSpecs},
            );
        });
    });
}
