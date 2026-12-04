/**
 * Tests that the 'enableDetailedJoinExplain' knob controls whether explain includes detailed join
 * estimation fields, when set via setParameter or query settings.
 *
 * @tags: [
 *   requires_sbe,
 * ]
 */
import {getCurrentFCV, isFCVlt} from "jstests/libs/feature_compatibility_version.js";
import {
    getAllPlanStages,
    getQueryPlanner,
    getWinningPlanFromExplain,
} from "jstests/libs/query/analyze_plan.js";
import {plannerStageIsJoinOptNode, setNonArrayValidator} from "jstests/libs/query/join_utils.js";
import {QuerySettingsUtils} from "jstests/libs/query/query_settings_utils.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";

describe("enableDetailedJoinExplain", function () {
    let rst;
    let coll;
    let qsutils;
    let pipeline;

    before(function () {
        // setQuerySettings is not supported on a standalone mongod.
        rst = new ReplSetTest({
            nodes: 1,
            nodeOptions: {
                setParameter: {
                    featureFlagQueryTypeInference: true,
                    internalEnableJoinOptimization: true,
                },
            },
        });
        rst.startSet();
        rst.initiate();
        const db = rst.getPrimary().getDB(jsTestName());

        // Query settings reject this knob below FCV 9.1, which some suites start at (e.g.
        // disagg without all feature flags starts at the last stable FCV).
        if (isFCVlt(db, "9.1")) {
            jsTest.log.info(`Skipping ${jsTestName()}: FCV is below 9.1`, {fcv: getCurrentFCV(db)});
            rst.stopSet();
            quit();
        }

        coll = db.base;
        const foreign = db.foreign;
        const docs = Array.from({length: 100}, (_, i) => ({_id: i, a: i}));
        for (const c of [coll, foreign]) {
            assert.commandWorked(c.insertMany(docs));
            setNonArrayValidator(c, ["a"]);
        }
        pipeline = [
            {$lookup: {from: foreign.getName(), localField: "a", foreignField: "a", as: "f"}},
            {$unwind: "$f"},
        ];
        qsutils = new QuerySettingsUtils(db, coll.getName());
    });

    after(function () {
        rst.stopSet();
    });

    afterEach(function () {
        setServerParameter(false);
    });

    function setServerParameter(value) {
        assert.commandWorked(
            coll.getDB().adminCommand({setParameter: 1, internalEnableDetailedJoinExplain: value}),
        );
    }

    function explain(aggOptions = {}) {
        return coll.explain().aggregate(pipeline, aggOptions);
    }

    function explainWithPersistentQuerySettings(queryKnobs) {
        const query = qsutils.makeAggregateQueryInstance({pipeline});
        return qsutils.withQuerySettings(query, {queryKnobs}, () => explain());
    }

    function assertDetailedJoinFields(explainOutput, expectDetails) {
        const joinOptimizer = getQueryPlanner(explainOutput).joinOptimizer;
        assert(joinOptimizer, "expected joinOptimizer in queryPlanner", {explainOutput});
        for (const field of ["metrics", "collectionsWithoutPageCount"]) {
            assert.eq(joinOptimizer.hasOwnProperty(field), expectDetails, `unexpected '${field}'`, {
                joinOptimizer,
            });
        }

        const joinStages = getAllPlanStages(getWinningPlanFromExplain(explainOutput)).filter(
            plannerStageIsJoinOptNode,
        );
        assert.gt(joinStages.length, 0, "expected join-optimized stages", {explainOutput});
        for (const stage of joinStages) {
            for (const field of ["joinCostComponents", "joinSelectivityEstimates"]) {
                assert.eq(stage.hasOwnProperty(field), expectDetails, `unexpected '${field}'`, {
                    stage,
                });
            }
        }

        assert.eq(joinStages.length, 1, "expected a single join", {explainOutput});
        const children = joinStages[0].inputStages;
        if (expectDetails) {
            // The base collection is node 0, and the collection embedded as 'f' is node 1.
            const joinNodeIds = Object.fromEntries(
                children.map((child) => [child.embedAs ?? "base", child.joinNodeId]),
            );
            assert.eq(joinNodeIds, {base: 0, f: 1}, "unexpected 'joinNodeId'", {explainOutput});
        } else {
            assert(
                children.every((child) => !child.hasOwnProperty("joinNodeId")),
                "unexpected 'joinNodeId'",
                {explainOutput},
            );
        }
    }

    it("is disabled by default", function () {
        assertDetailedJoinFields(explain(), false);
    });

    it("can be enabled via setParameter", function () {
        setServerParameter(true);
        assertDetailedJoinFields(explain(), true);
    });

    it("can be enabled via persistent query settings", function () {
        const queryKnobs = {enableDetailedJoinExplain: true};
        assertDetailedJoinFields(explainWithPersistentQuerySettings(queryKnobs), true);
    });

    it("can be disabled via persistent query settings, overriding setParameter", function () {
        setServerParameter(true);
        const queryKnobs = {enableDetailedJoinExplain: false};
        assertDetailedJoinFields(explainWithPersistentQuerySettings(queryKnobs), false);
    });

    it("can be enabled via per-command query settings", function () {
        const querySettings = {queryKnobs: {enableDetailedJoinExplain: true}};
        assertDetailedJoinFields(explain({querySettings}), true);
    });

    it("can be disabled via per-command query settings, overriding setParameter", function () {
        setServerParameter(true);
        const querySettings = {queryKnobs: {enableDetailedJoinExplain: false}};
        assertDetailedJoinFields(explain({querySettings}), false);
    });
});
