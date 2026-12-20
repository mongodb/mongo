/**
 * FSM test: Resume from cluster time verification for the db_present case.
 * Verifies that change streams can be resumed from various cluster times.
 *
 * The watch mode (collection, database, cluster) is controlled by TestData.watchMode,
 * set via matrix suite overrides for parallel execution across Evergreen tasks.
 *
 * With TestData.ignoreRemovedShards, a shard is removed after the writers finish and the
 * reader drains in tolerance mode (events held only by the removed shard may be lost).
 *
 * @tags: [
 *   assumes_balancer_off,
 *   does_not_support_stepdowns,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   requires_fcv_90,
 *   # The test spins up a multi-shard cluster and runs DDL commands; too slow for
 *   # sanitizer builds that add significant overhead.
 *   incompatible_aubsan,
 *   requires_sharding,
 *   tsan_incompatible,
 *   uses_change_streams,
 * ]
 */
import {runResumeTestCase} from "jstests/libs/util/change_stream/change_stream_sharding_fsm_test_cases.js";
import {State} from "jstests/libs/util/change_stream/change_stream_sharding_state.js";

runResumeTestCase(State.DATABASE_PRESENT_COLLECTION_ABSENT, "db_present");
