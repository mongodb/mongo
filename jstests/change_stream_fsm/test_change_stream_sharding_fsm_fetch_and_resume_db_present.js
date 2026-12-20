/**
 * FSM test: Fetch-one-and-resume vs continuous reading mode comparison for the db_present case.
 * Verifies that both reading modes produce equivalent results.
 *
 * The watch mode (collection, database, cluster) is controlled by TestData.watchMode,
 * set via matrix suite overrides for parallel execution across Evergreen tasks.
 *
 * With TestData.ignoreRemovedShards, this test is skipped. See SERVER-140703.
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
import {runFetchAndResumeTestCase} from "jstests/libs/util/change_stream/change_stream_sharding_fsm_test_cases.js";
import {State} from "jstests/libs/util/change_stream/change_stream_sharding_state.js";

runFetchAndResumeTestCase(State.DATABASE_PRESENT_COLLECTION_ABSENT, "db_present");
