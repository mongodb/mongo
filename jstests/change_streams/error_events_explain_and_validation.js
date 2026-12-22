/**
 * Tests that explain shows the stage that converts errors into events only for a stream opted in
 * with 'showErrorsAsEvents', and that a user pipeline cannot contain that internal stage.
 *
 * @tags: [
 *   featureFlagChangeStreamEmitErrorEvents,
 *   requires_fcv_91,
 *   assumes_unsharded_collection,
 *   do_not_wrap_aggregations_in_facets,
 *   uses_change_streams,
 *   requires_replication,
 *   assumes_against_mongod_not_mongos,
 * ]
 */
import {skipTestIfErrorsAsEventsDisabled} from "jstests/libs/query/change_stream_util.js";
import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";

skipTestIfErrorsAsEventsDisabled(db);

const testDB = db.getSiblingDB(jsTestName());
const collName = "test";
const kConvertErrorsStage = "$_internalChangeStreamConvertErrors";
// Location code for an internal stage in a user request.
const kInternalStageRejectedCode = 5491300;

// Explain shows internal change stream stages as {$changeStream: {stage: <name>}}. Returns the
// names of the stages of the explained pipeline, using that inner name for $changeStream stages.
function explainStageNames(changeStreamSpec) {
    const res = assert.commandWorked(
        testDB.runCommand({
            explain: {
                aggregate: collName,
                pipeline: [{$changeStream: changeStreamSpec}, {$addFields: {x: 1}}],
                cursor: {},
            },
            verbosity: "queryPlanner",
        }),
    );
    return res.stages.map((stage) => stage.$changeStream?.stage ?? Object.keys(stage)[0]);
}

describe("The error conversion stage of a change stream", function () {
    before(function () {
        assertDropAndRecreateCollection(testDB, collName);
    });

    after(function () {
        assert.commandWorked(testDB.dropDatabase());
    });

    it("is explained once, as the last stage, for an opted-in stream", function () {
        const stageNames = explainStageNames({showErrorsAsEvents: true});
        assert.eq(stageNames[stageNames.length - 1], kConvertErrorsStage, {stageNames});
        assert.eq(stageNames.filter((name) => name === kConvertErrorsStage).length, 1, {
            stageNames,
        });
    });

    it("is absent for a stream that is not opted in", function () {
        for (const spec of [{}, {showErrorsAsEvents: false}]) {
            const stageNames = explainStageNames(spec);
            assert(!stageNames.includes(kConvertErrorsStage), "Unexpected conversion stage", {
                spec,
                stageNames,
            });
        }
    });

    it("is rejected in a user pipeline", function () {
        assert.commandFailedWithCode(
            testDB.runCommand({
                aggregate: collName,
                pipeline: [
                    {$changeStream: {showErrorsAsEvents: true}},
                    {[kConvertErrorsStage]: {}},
                ],
                cursor: {},
            }),
            kInternalStageRejectedCode,
        );
    });
});
