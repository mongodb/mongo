/**
 * Tests type validation against unpacked time-series measurements.
 *
 * @tags: [
 *   multiversion_incompatible,
 *   requires_fcv_90,
 *   requires_timeseries,
 *   requires_non_retryable_commands,
 *   uses_explain,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";

describe("$_internalAssertDataAssumptions on time-series collections", function () {
    const coll = db[jsTestName()];
    let stageSupported = true;

    before(function () {
        assert(coll.drop());
        assert.commandWorked(
            db.createCollection(coll.getName(), {timeseries: {timeField: "time", metaField: "m"}}),
        );
        assert.commandWorked(
            coll.insert([
                {_id: 1, time: new Date(), m: {tag: "A"}, value: 10},
                {_id: 2, time: new Date(), m: {tag: "A"}, value: 20, arr: [1, 2]},
            ]),
        );

        try {
            coll.aggregate([{$_internalAssertDataAssumptions: {types: []}}]).toArray();
        } catch (e) {
            if (e.code === 40324) {
                jsTest.log.info("Skipping test: stage is not supported in this configuration");
                stageSupported = false;
                return;
            }
            throw e;
        }
    });

    after(() => assert(coll.drop()));

    it("validates scalar fields in unpacked measurements", function () {
        if (!stageSupported) {
            return;
        }
        // Validate measurement fields, including nested metadata, after unpacking the bucket.
        const scalarStage = {
            $_internalAssertDataAssumptions: {
                types: [
                    {path: "_id", bsonTypes: ["double"]},
                    {path: "time", bsonTypes: ["date"]},
                    {path: "value", bsonTypes: ["double"]},
                    {path: "m.tag", bsonTypes: ["string"]},
                ],
            },
        };
        const scalarResult = coll.aggregate([scalarStage]).toArray();
        assert.eq(scalarResult.length, 2);
        assert(!scalarResult[0].hasOwnProperty("control"), "Expected unpacked measurements");
    });

    const arrayPipeline = [
        {$match: {_id: 2}},
        {$_internalAssertDataAssumptions: {types: [{path: "arr", bsonTypes: ["double"]}]}},
    ];

    it("rejects an array field that is asserted to be scalar", function () {
        if (!stageSupported) {
            return;
        }
        assert.commandFailedWithCode(
            assert.throws(() => coll.aggregate(arrayPipeline).toArray()),
            14170401,
        );
    });

    it("skips validation during explain", function () {
        if (!stageSupported) {
            return;
        }
        assert(coll.explain().aggregate(arrayPipeline));
    });
});
