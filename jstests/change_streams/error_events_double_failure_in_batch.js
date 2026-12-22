/**
 * showErrorsAsEvents with a batched updateLookup stage: a pre-image lookup failure and an
 * updateLookup failure can be pending in the same batch. The pre-image stage sits below
 * updateLookup, so while updateLookup fills its batch it can already hit E4's pre-image failure
 * before it has looked up E1. Both must surface as error events in stream order, and the events in
 * between must still be delivered.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   requires_fcv_91,
 *   featureFlagChangeStreamOptimizedUpdateLookup,
 *   multiversion_incompatible,
 *   uses_change_streams,
 *   requires_replication,
 *   # Batch boundaries are only predictable when reading from the primary, outside transactions,
 *   # on an unsharded collection.
 *   assumes_read_preference_unchanged,
 *   change_stream_does_not_expect_txns,
 *   assumes_unsharded_collection,
 * ]
 */
import {skipTestIfErrorsAsEventsDisabled} from "jstests/libs/query/change_stream_util.js";
import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {withFailPointForAllShardsAndMongos} from "jstests/libs/fail_point_util.js";
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {after, describe, it} from "jstests/libs/mochalite.js";
import {
    expectedUpdateLookupEngine,
    ServerStatusMetrics,
    UpdateLookupExecutor,
} from "jstests/libs/query/change_stream_metrics_util.js";

skipTestIfErrorsAsEventsDisabled(db);

describe("showErrorsAsEvents with two failures pending in one updateLookup batch", function () {
    const testDB = db.getSiblingDB(jsTestName());
    const collName = "test";

    after(function () {
        testDB.getCollection(collName).drop();
    });

    it("surfaces both error events in stream order", function () {
        const testColl = assertDropAndRecreateCollection(testDB, collName);
        assert.commandWorked(
            testDB.runCommand({collMod: collName, changeStreamPreAndPostImages: {enabled: true}}),
        );
        const updateIds = [1, 2, 3, 4];
        assert.commandWorked(testColl.insertMany(updateIds.map((_id) => ({_id}))));

        const cursorId = assert.commandWorked(
            testDB.runCommand({
                aggregate: collName,
                pipeline: [
                    {
                        $changeStream: {
                            showErrorsAsEvents: true,
                            fullDocumentBeforeChange: "whenAvailable",
                            fullDocument: "updateLookup",
                        },
                    },
                ],
                cursor: {batchSize: 0},
                querySettings: {queryKnobs: {changeStreamUpdateLookupMaxBatchSize: 10}},
            }),
        ).cursor.id;

        // An awaitData getMore enriches its first event alone. Make that an insert (no lookups),
        // so the updates E1..E4 then form one batch.
        assert.commandWorked(testColl.insertOne({_id: 0}));
        for (const _id of updateIds) {
            assert.commandWorked(testColl.updateOne({_id}, {$set: {v: 1}}));
        }

        const events = [];
        const delta = ServerStatusMetrics.withServerStatusMetricsAcrossCluster(testDB, () =>
            // updateLookup fails on E1. The pre-image lookup lets E1..E3 through and fails on E4,
            // which updateLookup reaches while filling, before it looks up E1.
            withFailPointForAllShardsAndMongos({
                conn: testDB.getMongo(),
                failPointName: "failChangeStreamUpdateLookup",
                failPointMode: {times: 1},
                callback: () =>
                    withFailPointForAllShardsAndMongos({
                        conn: testDB.getMongo(),
                        failPointName: "failChangeStreamPreImageLookup",
                        failPointMode: {skip: 3},
                        callback: () =>
                            assert.soon(() => {
                                events.push(
                                    ...assert.commandWorked(
                                        testDB.runCommand({
                                            getMore: cursorId,
                                            collection: collName,
                                        }),
                                    ).cursor.nextBatch,
                                );
                                return events.length >= 1 + updateIds.length;
                            }),
                    }),
            }),
        );
        assert.commandWorked(testDB.runCommand({killCursors: collName, cursors: [cursorId]}));

        const summary = events.map((e) => ({
            operationType: e.operationType,
            _id: e.documentKey._id,
            failpoint: e.error?.message,
        }));
        const errorAt = (_id, failPointName) => ({
            operationType: "error",
            _id,
            failpoint: `failpoint ${failPointName}`,
        });
        assert.docEq(
            [
                {operationType: "insert", _id: 0, failpoint: undefined},
                errorAt(1, "failChangeStreamUpdateLookup"),
                {operationType: "update", _id: 2, failpoint: undefined},
                {operationType: "update", _id: 3, failpoint: undefined},
                errorAt(4, "failChangeStreamPreImageLookup"),
            ],
            summary,
            {events},
        );
        for (const e of events.filter((e) => e.operationType === "error")) {
            assert.eq("internal-pipeline", e.error.source, {e});
        }

        // The insert is enriched alone; then E1..E4 are filled once, and enrichment runs twice:
        // up to E1's failure, then E2..E3. Database- and cluster-wide passthroughs don't batch
        // updateLookup: there I0..E3 are enriched one at a time (E4 fails before enrichment).
        if (!FixtureHelpers.isMongos(testDB)) {
            const isBatching = expectedUpdateLookupEngine() === UpdateLookupExecutor.kSBE;
            assert.eq(isBatching ? 3 : 4, delta.changeStreams?.updateLookup?.enrichBatchesStarted, {
                delta,
            });
        }
    });
});
