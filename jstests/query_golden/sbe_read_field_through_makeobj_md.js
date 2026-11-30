/**
 * @tags: [requires_fcv_91]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getEngine, getQueryPlanner} from "jstests/libs/query/analyze_plan.js";
import {code, line, linebreak, section, subSection} from "jstests/libs/query/pretty_md.js";
import {normalizeArray} from "jstests/libs/query_optimization/golden_test.js";
import {getParameters, setParameters} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

const uuidRegex = /@"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}"/g;

describe("SBE reads fields through makeObj", function () {
    const local = db[jsTestName()];
    const foreign = db[jsTestName() + "_foreign"];
    const localDocs = [
        {_id: 0, key: 1, kept: "present", joined: "old value"},
        {_id: 1, key: 2, kept: null, joined: "old value"},
        {_id: 2, key: 3},
    ];
    const match = {_id: 0, key: 1};
    const lookup = {
        $lookup: {from: foreign.getName(), localField: "key", foreignField: "key", as: "joined"},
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

    function check(name, projection, expected, needsObject) {
        const pipeline = [lookup, {$project: {_id: 0, ...projection}}];
        const options = {allowDiskUse: false};
        section(name);
        subSection("Pipeline");
        code(tojson(pipeline));
        subSection("Options");
        code(tojsononeline(options));

        const conn = db.getMongo();
        const params = {
            internalQueryFrameworkControl: "trySbeEngine",
            featureFlagCostBasedRanker: false,
            featureFlagSbeEfficientBoundaryMaterialization: true,
            featureFlagSbeBlueprintRewrites: false,
        };
        const previous = getParameters(conn, Object.keys(params));
        try {
            for (const rewrites of [false, true]) {
                subSection(rewrites ? "With blueprint rewrites" : "Without blueprint rewrites");
                assert.commandWorked(
                    setParameters(conn, {...params, featureFlagSbeBlueprintRewrites: rewrites}),
                );
                local.getPlanCache().clear();

                const results = local.aggregate(pipeline, options).toArray();
                assert.sameMembers(results, expected);
                line("Results:");
                code(normalizeArray(results), "text");

                const explain = local.explain().aggregate(pipeline, options);
                assert.eq("sbe", getEngine(explain), "pipeline must run in SBE", {explain});
                const stages = getQueryPlanner(explain).winningPlan.slotBasedPlan.stages;
                const context = {rewrites, stages};
                assert.eq(
                    !rewrites || needsObject,
                    stages.includes("makeObj("),
                    "unexpected lookup result object materialization",
                    context,
                );
                assert.eq(
                    !rewrites,
                    /getField\(s\d+, "joined"\)/.test(stages),
                    "unexpected read of joined from the lookup result object",
                    context,
                );
                line("SBE stages:");
                code(stages.replace(uuidRegex, '@"UUID"').replace(/[ \t]+$/gm, ""), "text");
            }
        } finally {
            assert.commandWorked(setParameters(conn, previous));
        }
    }

    it("eliminates the intermediate object when only its fields are read", function () {
        check(
            "Only fields of the lookup result are read",
            {kept: "$kept", matches: "$joined"},
            [{kept: "present", matches: [match]}, {kept: null, matches: []}, {matches: []}],
            false,
        );
    });

    it("rewrites the field read without eliminating an object that is still needed", function () {
        linebreak();
        check(
            "The whole lookup result is also read",
            {doc: "$$ROOT", matches: "$joined"},
            localDocs.map((doc, i) => {
                const matches = i === 0 ? [match] : [];
                return {doc: {...doc, joined: matches}, matches};
            }),
            true,
        );
    });
});
