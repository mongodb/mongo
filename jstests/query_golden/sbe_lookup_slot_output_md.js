/**
 * @tags: [requires_fcv_91]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getEngine, getPlanStage, getQueryPlanner} from "jstests/libs/query/analyze_plan.js";
import {code, linebreak, section, subSection} from "jstests/libs/query/pretty_md.js";
import {normalizeArray} from "jstests/libs/query_optimization/golden_test.js";
import {getParameters, setParameters} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

const uuidRegex = /@"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}"/g;

describe("SBE lookup slot output", function () {
    const local = db[jsTestName()];
    const foreign = db[jsTestName() + "_foreign"];
    const localDocs = [
        {_id: 0, joined: "old value", key: 1, kept: "present"},
        {_id: 1, key: 2, kept: null, joined: "old value"},
        {_id: 2, key: 3},
    ];
    const match = {_id: 0, key: 1};
    const lookup = {
        $lookup: {from: foreign.getName(), localField: "key", foreignField: "key", as: "joined"},
    };
    const params = {
        internalQueryFrameworkControl: "trySbeEngine",
        featureFlagCostBasedRanker: false,
        featureFlagSbeEfficientBoundaryMaterialization: true,
        featureFlagSbeBlueprintRewrites: false,
    };

    before(function () {
        local.drop();
        foreign.drop();
        assert.commandWorked(local.insertMany(localDocs));
        assert.commandWorked(foreign.insert(match));
    });

    after(function () {
        local.drop();
        foreign.drop();
    });

    let firstCase = true;
    function check(name, pipeline, expected, strategy = "NestedLoopJoin") {
        const options = {allowDiskUse: strategy === "HashJoin"};
        if (!firstCase) {
            linebreak();
        }
        firstCase = false;
        section(name);
        subSection("Pipeline");
        code(tojson(pipeline));
        subSection("Options");
        code(tojsononeline(options));

        const conn = db.getMongo();
        const previous = getParameters(conn, Object.keys(params));
        try {
            assert.commandWorked(setParameters(conn, params));
            local.getPlanCache().clear();

            const results = local.aggregate(pipeline, options).toArray();
            assert.sameMembers(
                results,
                expected,
                "unexpected pipeline results",
                (actual, expected) => bsonWoCompare(actual, expected) === 0,
                {strategy, pipeline},
            );
            subSection("Results");
            code(normalizeArray(results), "text");

            const explain = local.explain().aggregate(pipeline, options);
            assert.eq("sbe", getEngine(explain), "pipeline must run in SBE", {explain});
            const {queryPlan, slotBasedPlan} = getQueryPlanner(explain).winningPlan;
            const join = getPlanStage(queryPlan, "EQ_LOOKUP");
            assert.eq(strategy, join?.strategy, "unexpected lookup strategy", {queryPlan});
            subSection("SBE stages");
            code(
                slotBasedPlan.stages.replace(uuidRegex, '@"UUID"').replace(/[ \t]+$/gm, ""),
                "text",
            );
        } finally {
            assert.commandWorked(setParameters(conn, previous));
        }
    }

    for (const strategy of ["NestedLoopJoin", "HashJoin", "IndexedLoopJoin"]) {
        it(`${strategy} followed by a field-only projection`, function () {
            const indexed = strategy === "IndexedLoopJoin";
            if (indexed) {
                assert.commandWorked(foreign.createIndex({key: 1}));
            }
            try {
                check(
                    `${strategy} followed by a field-only projection`,
                    [lookup, {$project: {_id: 0, kept: "$kept", matches: "$joined"}}],
                    [{kept: "present", matches: [match]}, {kept: null, matches: []}, {matches: []}],
                    strategy,
                );
            } finally {
                if (indexed) {
                    assert.commandWorked(foreign.dropIndex({key: 1}));
                }
            }
        });
    }

    it("runs a lookup followed by addFields", function () {
        check(
            "Nested-loop lookup followed by addFields",
            [lookup, {$addFields: {copied: "$joined"}}],
            localDocs.map((doc, i) => {
                const matches = i === 0 ? [match] : [];
                return {...doc, joined: matches, copied: matches};
            }),
        );
    });

    it("reads fields and the entire lookup result", function () {
        check(
            "The whole lookup result is read",
            [lookup, {$project: {_id: 0, doc: "$$ROOT", matches: "$joined"}}],
            localDocs.map((doc, i) => {
                const matches = i === 0 ? [match] : [];
                return {doc: {...doc, joined: matches}, matches};
            }),
        );
    });
});
