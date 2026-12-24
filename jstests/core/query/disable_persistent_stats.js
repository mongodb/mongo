/**
 * Verifies that internalQueryDisablePersistentStats bypasses persisted samples during CBR
 * planning and rejects persisted analyze modes without dropping existing statistics.
 *
 * @tags: [
 *   # Secondary reads may run explain before analyze writes replicate to secondaries.
 *   assumes_read_preference_unchanged,
 *   # runWithParamsAllNonConfigNodes requires a stable shard list.
 *   assumes_stable_shard_list,
 *   # analyze fieldStats/compoundNdv are not supported on sharded collections.
 *   assumes_unsharded_collection,
 *   # internalQueryDisablePersistentStats is FCV 9.1+ gated.
 *   cannot_run_during_upgrade_downgrade,
 *   # setParameter is not failover-tolerant.
 *   does_not_support_stepdowns,
 *   # analyze and setParameter cannot run inside multi-statement transactions.
 *   does_not_support_transactions,
 *   # analyze is not supported on time-series collections.
 *   exclude_from_timeseries_crud_passthrough,
 *   featureFlagPersistentStats,
 *   # setParameter may hang on nodes undergoing initial sync.
 *   incompatible_with_initial_sync,
 *   requires_fcv_91,
 * ]
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getQueryPlanner} from "jstests/libs/query/analyze_plan.js";
import {
    getPlanRankerConfig,
    setPlanRankerConfigOnAllNonConfigNodes,
} from "jstests/libs/query/cbr_utils.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

describe("internalQueryDisablePersistentStats", function () {
    const coll = db[jsTestName()];
    const sampleSize = 10;
    const analyzeModes = [
        {statType: "sample"},
        {statType: "fieldStats"},
        {statType: "fieldStats", key: "a"},
        {statType: "compoundNdv", key: ["a", "b"]},
    ];

    before(function () {
        coll.drop();
        assert.commandWorked(coll.insertMany(Array.from({length: 100}, (_, i) => ({a: i, b: i}))));
        assert.commandWorked(coll.createIndexes([{a: 1}, {b: 1}]));
    });

    after(function () {
        coll.drop();
    });

    function explainSampleMeta() {
        const priorConfig = getPlanRankerConfig(db);
        try {
            setPlanRankerConfigOnAllNonConfigNodes(db.getMongo(), {
                featureFlagCostBasedRanker: true,
                internalQueryPlanRanker: "costBased",
                internalQueryCBRCEMode: "samplingCE",
                internalSamplingSizeOverride: sampleSize,
            });
            return runWithParamsAllNonConfigNodes(
                db,
                {
                    internalQuerySamplingCEMethod: "random",
                    internalQuerySamplingBySequentialScan: false,
                    internalQuerySamplingByStrides: false,
                },
                () => {
                    const explain = coll.find({a: {$gte: 0}, b: {$gte: 0}}).explain();
                    return getQueryPlanner(explain).ceSamplingMetadata?.[coll.getFullName()];
                },
            );
        } finally {
            setPlanRankerConfigOnAllNonConfigNodes(db.getMongo(), priorConfig);
        }
    }

    it("bypasses persisted samples and blocks persisted analyze only while disabled", function () {
        runWithParamsAllNonConfigNodes(
            db,
            {
                internalQueryEnablePersistentNDVStats: true,
                internalSamplingSizeOverride: sampleSize,
                internalJoinPlanSamplingSize: sampleSize,
            },
            () => {
                for (const mode of analyzeModes) {
                    assert.commandWorked(db.runCommand({analyze: coll.getName(), ...mode}));
                }
                const initial = explainSampleMeta();
                assert.eq("persisted", initial?.sampleSource, "expected persisted sample", {
                    initial,
                });

                runWithParamsAllNonConfigNodes(
                    db,
                    {internalQueryDisablePersistentStats: true},
                    () => {
                        const bypassed = explainSampleMeta();
                        assert.eq(
                            "onTheFly",
                            bypassed?.sampleSource,
                            "expected on-the-fly sampling while disabled",
                            {bypassed},
                        );
                        for (const mode of analyzeModes) {
                            assert.commandFailedWithCode(
                                db.runCommand({analyze: coll.getName(), ...mode}),
                                ErrorCodes.CommandNotSupported,
                            );
                        }
                    },
                );

                const resumed = explainSampleMeta();
                assert.eq("persisted", resumed?.sampleSource, "expected persisted sample", {
                    resumed,
                });
                assert.eq(
                    initial.sampleCreatedAt,
                    resumed.sampleCreatedAt,
                    "expected the original persisted sample to be preserved and reused",
                );
                for (const mode of analyzeModes) {
                    assert.commandWorked(db.runCommand({analyze: coll.getName(), ...mode}));
                }
            },
        );
    });
});
