/**
 * Reproduces `$dateTrunc` SBE compile-time specialization with invalid constant-folded arguments.
 *
 * @tags: [
 *     requires_sbe,
 *     # The facet passthrough changes the plan so this test no longer exercises SBE.
 *     do_not_wrap_aggregations_in_facets,
 *     # We're checking constant folding behavior, so we want the pipeline expression optimizer enabled.
 *     requires_pipeline_optimization
 * ]
 */
import {describe, it} from "jstests/libs/mochalite.js";
import {assertEngine} from "jstests/libs/query/analyze_plan.js";

const date = new Date("2020-01-01T00:00:00Z");
const invalidFoldedValue = {$mod: [null, "$a"]};
const foldsToNull = {$eq: [invalidFoldedValue, null]};
const invalidUnitAfterFolding = {$cond: [foldsToNull, "century", "day"]};
const negativeBinSizeAfterFolding = {$cond: [foldsToNull, -1, 1]};
const invalidTimezoneAfterFolding = {$cond: [foldsToNull, "Not/A_Timezone", "UTC"]};
const invalidStartOfWeekAfterFolding = {$cond: [foldsToNull, "someday", "sun"]};
const testDB = db.getSiblingDB(jsTestName());
const coll = testDB[jsTestName()];
assert.commandWorked(testDB.dropDatabase());
assert.commandWorked(coll.insert({}));

function assertDateTruncReturnsNull(spec) {
    const pipeline = [{$group: {_id: {$dateTrunc: spec}}}];
    assertEngine(pipeline, "sbe", coll);
    assert.eq([{_id: null}], coll.aggregate(pipeline).toArray());
}

function assertDateTruncFailsWithCode(spec, code) {
    const pipeline = [{$group: {_id: {$dateTrunc: spec}}}];
    assert.throwsWithCode(() => coll.aggregate(pipeline).toArray(), code);
}

describe("$dateTrunc with invalid arguments", function () {
    it("invalid unit", function () {
        assertDateTruncFailsWithCode({date, unit: "century", timezone: "UTC"}, 9);
        assertDateTruncFailsWithCode(
            {date, unit: invalidUnitAfterFolding, timezone: "UTC"},
            7157936,
        );
        assertDateTruncReturnsNull({date, unit: null, timezone: "UTC"});
        assertDateTruncReturnsNull({date, unit: invalidFoldedValue, timezone: "UTC"});
    });

    it("invalid binSize", function () {
        assertDateTruncFailsWithCode({date, unit: "day", binSize: -1, timezone: "UTC"}, 5439018);
        assertDateTruncFailsWithCode(
            {date, unit: "day", binSize: negativeBinSizeAfterFolding, timezone: "UTC"},
            7157940,
        );
        assertDateTruncReturnsNull({date, unit: "day", binSize: null, timezone: "UTC"});
        assertDateTruncReturnsNull({
            date,
            unit: "day",
            binSize: invalidFoldedValue,
            timezone: "UTC",
        });
    });

    it("invalid timezone", function () {
        assertDateTruncFailsWithCode({date, unit: "day", timezone: "Not/A_Timezone"}, 40485);
        assertDateTruncFailsWithCode(
            {date, unit: "day", timezone: invalidTimezoneAfterFolding},
            7157931,
        );
        assertDateTruncReturnsNull({date, unit: "day", timezone: null});
        assertDateTruncReturnsNull({date, unit: "day", timezone: invalidFoldedValue});
    });

    it("invalid startOfWeek", function () {
        assertDateTruncFailsWithCode(
            {date, unit: "week", timezone: "UTC", startOfWeek: "someday"},
            5439016,
        );
        assertDateTruncFailsWithCode(
            {
                date,
                unit: "week",
                timezone: "UTC",
                startOfWeek: invalidStartOfWeekAfterFolding,
            },
            7157944,
        );
        assertDateTruncReturnsNull({
            date,
            unit: "week",
            timezone: "UTC",
            startOfWeek: null,
        });
        assertDateTruncReturnsNull({
            date,
            unit: "week",
            timezone: "UTC",
            startOfWeek: invalidFoldedValue,
        });
    });
});
