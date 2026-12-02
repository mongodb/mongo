/**
 * FSM test: Pairwise change stream comparison.
 * Runs two readers with different configurations on the same data and verifies
 * they produce identical event sequences.
 *
 * Modes (controlled by TestData):
 * - Default: V1 vs V2 change stream version comparison.
 * - pairwiseIrs: Strict vs ignoreRemovedShards comparison (both v2, on the intact cluster).
 *
 * The watch mode (collection, database, cluster) is controlled by TestData.watchMode,
 * set via matrix suite overrides for parallel execution across Evergreen tasks.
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
    kIrsV2ReaderSpec,
    kV1ReaderSpec,
    kV2ReaderSpec,
    resolveWatchConfig,
    TEST_SEED,
    worldSpecFor,
} from "jstests/libs/util/change_stream/change_stream_sharding_utils.js";
import {State} from "jstests/libs/util/change_stream/change_stream_sharding_state.js";
import {SequentialPairwiseFetchingTestCase} from "jstests/libs/util/change_stream/change_stream_verifier.js";
import {fromStringToWatchMode} from "jstests/libs/query/change_stream_util.js";
import {describe, it, beforeEach, afterEach} from "jstests/libs/mochalite.js";

for (const [startState, label] of [
    [State.DATABASE_ABSENT, "db_absent"],
    [State.DATABASE_PRESENT_COLLECTION_ABSENT, "db_present"],
]) {
    describe(`Change Stream Sharding FSM Comparison`, function () {
        const watchMode = fromStringToWatchMode(TestData.watchMode || "collection");
        const writers = resolveWatchConfig(startState, watchMode);
        const pairwiseIrs = TestData.pairwiseIrs || false;

        // v1 vs v2 by default; strict vs ignoreRemovedShards under pairwiseIrs.
        const [controlReaderSpec, experimentReaderSpec] = pairwiseIrs
            ? [kV2ReaderSpec, kIrsV2ReaderSpec]
            : [kV1ReaderSpec, kV2ReaderSpec];

        let driver;

        beforeEach(function () {
            driver = new FSMTestDriver({testName: `comparison_${label}`});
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

            // Both readers read concurrently with the writers, under the background
            // mutator when the suite enables it.
            driver.withBackgroundMutator(
                () => {
                    writerSpecs.forEach((ws) => driver.startWriter(ws));
                    driver.startReader(controlReaderSpec, writerSpecs);
                    driver.startReader(experimentReaderSpec, writerSpecs);
                    driver.joinAll();
                },
                {seed: TEST_SEED},
            );
            driver.verify(
                [
                    new SequentialPairwiseFetchingTestCase(
                        controlReaderSpec.instanceName,
                        experimentReaderSpec.instanceName,
                    ),
                ],
                {writerSpecs},
            );
        });
    });
}
