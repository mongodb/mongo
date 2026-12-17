/**
 * samplingCE must handle non-multikey indexes containing positional path components (e.g. "a.0").
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getPlanStage, getWinningPlanFromExplain} from "jstests/libs/query/analyze_plan.js";
import {getPlanRankerConfig, setPlanRankerConfig} from "jstests/libs/query/cbr_utils.js";

describe("samplingCE with positional path index components", function () {
    const coll = db[jsTestName()];
    let prevPlanRankerConfig;

    before(function () {
        prevPlanRankerConfig = getPlanRankerConfig(db);
        setPlanRankerConfig(db, {
            featureFlagCostBasedRanker: true,
            internalQueryPlanRanker: "costBased",
            internalQueryCBRCEMode: "samplingCE",
        });
    });

    after(function () {
        setPlanRankerConfig(db, prevPlanRankerConfig);
        coll.drop();
    });

    function getIxScanStage(explain) {
        const ixscan = getPlanStage(getWinningPlanFromExplain(explain), "IXSCAN");
        assert.neq(ixscan, null, "expected an IXSCAN winning plan", {explain});
        return ixscan;
    }

    it("does not fail on a non-multikey positional index with no matching documents", function () {
        coll.drop();
        assert.commandWorked(coll.insertOne({a: [0]}));
        assert.commandWorked(coll.createIndex({"a.0": 1, b: 1}));

        // Use V3 explain ("plannerStats") so CBR seek estimates are exposed under both classic
        // and SBE.
        const explain = assert.commandWorked(
            coll.find({"a.0": {$gt: 0}, b: 0}).explain("plannerStats"),
        );
        const ixscan = getIxScanStage(explain);
        assert.eq(ixscan.isMultiKey, false, "index should not be multikey", {ixscan, explain});
        assert.eq(
            ixscan.statistics?.costBased?.indexSeekEstimate,
            1,
            "expected a single seek when no sampled document matches",
            {ixscan, explain},
        );
    });

    it("estimates seeks for a non-multikey positional compound index", function () {
        coll.drop();
        const numDocs = 20;
        assert.commandWorked(
            coll.insertMany(Array.from({length: numDocs}, (_, i) => ({a: [i, i * 10], b: 0}))),
        );
        assert.commandWorked(coll.createIndex({"a.0": 1, b: 1}));

        const explain = assert.commandWorked(
            coll.find({"a.0": {$gt: 0}, b: 0}).explain("plannerStats"),
        );
        const ixscan = getIxScanStage(explain);
        assert.eq(ixscan.isMultiKey, false, "index should not be multikey", {ixscan, explain});
        assert.eq(
            ixscan.statistics?.costBased?.indexSeekEstimate,
            numDocs - 1,
            "expected seek estimate to reflect distinct matching a.0 values",
            {ixscan, explain},
        );
    });
});
