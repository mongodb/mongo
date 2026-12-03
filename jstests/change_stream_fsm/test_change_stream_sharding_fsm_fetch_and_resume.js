/**
 * FSM test: Fetch-one-and-resume vs continuous reading mode comparison.
 * Verifies that both reading modes produce equivalent results.
 *
 * The watch mode (collection, database, cluster) is controlled by TestData.watchMode,
 * set via matrix suite overrides for parallel execution across Evergreen tasks.
 *
 * With TestData.ignoreRemovedShards, a shard is removed after the writers finish and a
 * single drain reader runs in tolerance mode (events held only by the removed shard may
 * be lost, so there is no continuous baseline to pair against).
 *
 * @tags: [
 *   assumes_balancer_off,
 *   does_not_support_stepdowns,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   tsan_incompatible,
 *   incompatible_aubsan,
 *   requires_fcv_90,
 *   requires_sharding,
 *   uses_change_streams,
 * ]
 */
import {FSMTestDriver} from "jstests/libs/util/change_stream/change_stream_fsm_test_driver.js";
import {WriterSpecBuilder} from "jstests/libs/util/change_stream/change_stream_writer_spec_builder.js";
import {ShardingCommandGenerator} from "jstests/libs/util/change_stream/change_stream_sharding_command_generator.js";
import {ShardingCommandGeneratorParams} from "jstests/libs/util/change_stream/change_stream_sharding_command_generator_params.js";
import {ShardedCollectionTestModel as CollectionTestModel} from "jstests/libs/util/change_stream/change_stream_sharding_test_model.js";
import {
    kContinuousReaderSpec,
    kFoarReaderSpec,
    kIrsFoarReaderSpec,
    kPbrtReaderSpec,
    resolveWatchConfig,
    TEST_SEED,
    worldSpecFor,
} from "jstests/libs/util/change_stream/change_stream_sharding_utils.js";
import {State} from "jstests/libs/util/change_stream/change_stream_sharding_state.js";
import {
    SequentialPairwiseFetchingTestCase,
    SingleReaderVerificationTestCase,
} from "jstests/libs/util/change_stream/change_stream_verifier.js";
import {fromStringToWatchMode} from "jstests/libs/query/change_stream_util.js";
import {describe, it, beforeEach, afterEach} from "jstests/libs/mochalite.js";

// TODO: SERVER-140703 Fix IRS mode and resumability.
const ignoreRemovedShards = TestData.ignoreRemovedShards || false;
if (ignoreRemovedShards) {
    quit();
}

for (const [startState, label] of [
    [State.DATABASE_ABSENT, "db_absent"],
    [State.DATABASE_PRESENT_COLLECTION_ABSENT, "db_present"],
]) {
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
