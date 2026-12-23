/**
 * Property-based test for the dependency graph's data assumptions.
 *
 * When 'internalEnableDependencyGraphValidation' is on, the server injects
 * $_internalAssertDataAssumptions stages to check the graph's assumptions at runtime. The server is
 * therefore its own oracle: this test only has to generate pipelines and data that stress the analysis.
 *
 * Type predicates, renames and paired stages exercise the graph on array and indexed non-array data.
 *
 * @tags: [
 * query_intensive_pbt,
 * assumes_no_implicit_collection_creation_on_get_collection,
 * requires_fcv_90,
 * ]
 */

import {
    getAssignableFieldArb,
    getFieldArb,
    leafParameterArb,
    nonEmptyDottedDollarFieldArb,
} from "jstests/libs/property_test_helpers/models/basic_models.js";
import {
    getDatasetModel,
    getDocModel,
} from "jstests/libs/property_test_helpers/models/document_models.js";
import {groupArb} from "jstests/libs/property_test_helpers/models/group_models.js";
import {
    getEqLookupArb,
    getEqLookupUnwindArb,
} from "jstests/libs/property_test_helpers/models/lookup_models.js";
import {oneof, singleKeyObjArb} from "jstests/libs/property_test_helpers/models/model_utils.js";
import {
    getComputedProjectArb,
    multipleFieldProjectArb,
    simpleProjectArb,
} from "jstests/libs/property_test_helpers/models/project_models.js";
import {
    addFieldsConstArb,
    getAddFieldsVarArb,
    getAggPipelineArb,
    replaceRootArb,
    unwindArb,
} from "jstests/libs/property_test_helpers/models/query_models.js";
import {makeWorkloadModel} from "jstests/libs/property_test_helpers/models/workload_models.js";
import {getDifferentlyShapedQueries} from "jstests/libs/property_test_helpers/common_properties.js";
import {testProperty} from "jstests/libs/property_test_helpers/property_testing_utils.js";
import {isSlowBuild} from "jstests/libs/query/aggregation_pipeline_utils.js";
import {runWithKnobs} from "jstests/libs/query/knob_utils.js";
import {fc} from "jstests/third_party/fast_check/fc-3.1.0.js";

if (isSlowBuild(db)) {
    jsTest.log.info("Returning early because debug is on, opt is off, or a sanitizer is enabled.");
    quit();
}

const knobRes = db.adminCommand({getParameter: 1, internalEnableDependencyGraphValidation: 1});
if (!knobRes.ok || !knobRes.internalEnableDependencyGraphValidation) {
    jsTest.log.info(
        "Returning early because dependency graph validation is not enabled. This test only does " +
            "work when the validation knob is on.",
    );
    quit();
}

// We run the PBT on two collections, to provide different index multikeyness, which is important
// to vary as input to the graph. The arrays collection may have documents with arrays on some
// fields, whereas the no_arrays will not have any arrays. Both collections have indexes on the
// same generated paths.
const arraysColl = db.dependency_graph_pbt_arrays;
const noArraysColl = db.dependency_graph_pbt_no_arrays;

/// Data modelling

// Checks if we have any arrays.
function containsArray(value) {
    if (Array.isArray(value)) {
        return true;
    }
    return value !== null && typeof value === "object" && Object.values(value).some(containsArray);
}

/**
 * Both datasets are sampled from the same schema, with scalar fields, an object with scalar
 * children and a field that can contain scalars or nested arrays.
 * The arrays dataset allows arrays but does not require them in each document.
 * The array-free dataset rejects arrays at every depth.
 */
const docModel = getDocModel();
const arraysDocsModel = getDatasetModel({
    maxNumDocs: 20,
});
const noArraysDocsModel = getDatasetModel({
    maxNumDocs: 20,
    docModel: docModel.filter((doc) => {
        return !containsArray(doc);
    }),
});

/*
 * Choose index paths from the document fields. The selected paths vary independently of the
 * pipeline.
 */
const indexPathsModel = fc.uniqueArray(getFieldArb(false), {minLength: 1, maxLength: 5});

//
// Match modelling
//

// Produces {$type: type} or {$_internalSchemaType: type}.
const typeConditionArb = singleKeyObjArb(
    fc.constantFrom("$type", "$_internalSchemaType"),
    fc.constantFrom("array", "string"),
);

// Produces single-field type predicates, potentially under $not.
const typePredicateArb = singleKeyObjArb(
    getFieldArb(false),
    oneof(typeConditionArb, fc.record({$not: typeConditionArb})),
);

// Produces field/field equality expressions.
const equalityExprArb = fc.record({
    $eq: fc.tuple(nonEmptyDottedDollarFieldArb, nonEmptyDottedDollarFieldArb),
});

const exprPredicateArb = fc.record({
    $expr: oneof(equalityExprArb, fc.record({$not: fc.tuple(equalityExprArb)})),
});

// Produces {$match: {$and: [type predicate, equality predicate]}}.
const matchArb = fc.record({
    $match: fc.record({$and: fc.tuple(typePredicateArb, exprPredicateArb)}),
});

//
// Field specs modelling
//

/*
 * Assignments target non-empty top-level fields other than _id. Computed values are field
 * references, including dotted paths, or scalar literals.
 * Assignments and computed projections cover both renames and replacing fields with constants.
 */
const destinationFieldArb = getAssignableFieldArb(false);
const computedValueArb = oneof(
    nonEmptyDottedDollarFieldArb,
    fc.record({$literal: leafParameterArb}),
);

//
// Stages modelling
//

// Foreign pipelines use an optional match followed by a limit to bound the join output.
const lookupPipelineArb = oneof(
    fc.constant([{$limit: 1}]),
    matchArb.map((match) => {
        return [match, {$limit: 1}];
    }),
);

/*
 * Produces equality-form lookups against the array-free collection, either alone or followed by
 * an unwind of the same output path. The paired form varies unwind preservation.
 */
const lookupArb = fc
    .tuple(
        oneof(
            getEqLookupArb(noArraysColl.getName()).map((lookup) => {
                return [lookup];
            }),
            getEqLookupUnwindArb(fc.constant(noArraysColl.getName())),
        ),
        lookupPipelineArb,
    )
    .map(([[lookup, ...followingStages], pipeline]) => {
        return [{$lookup: {...lookup.$lookup, pipeline}}, ...followingStages];
    });

const aggModel = getAggPipelineArb({
    allowedStages: [
        matchArb,
        // Produces single- or multiple-field inclusion/exclusion projections.
        simpleProjectArb,
        multipleFieldProjectArb,
        // Produces scalar field assignments.
        addFieldsConstArb,
        // Produces assignments from field references or explicit scalar literals.
        getAddFieldsVarArb(destinationFieldArb, computedValueArb),
        // Produces field renames independently of literal assignments.
        getAddFieldsVarArb(getAssignableFieldArb(false), nonEmptyDottedDollarFieldArb),
        // Produces computed projections from field references or scalar literals.
        getComputedProjectArb(destinationFieldArb, computedValueArb),
        // Produces unwinds with varying preservation and optional array-index output.
        unwindArb,
        // Produces field or null group keys with count, sum, min/max and minN/maxN accumulations.
        groupArb,
        // Produces root replacement by merging a field assignment into the current document.
        replaceRootArb,
        lookupArb,
    ],
}).map((stages) => {
    return {pipeline: stages.flat(), options: {}};
});

//
// PBT test
//

const kTypeValidationFailed = 14170401;
const kLegacyArraynessValidationFailed = 12508302;
const numRuns = 20;
const numQueriesPerRun = 100;

function setUpCollections(arraysDocs, noArraysDocs, indexPaths) {
    arraysColl.drop();
    noArraysColl.drop();
    assert.commandWorked(arraysColl.insert(arraysDocs));
    assert.commandWorked(noArraysColl.insert(noArraysDocs));
    for (const path of indexPaths) {
        assert.commandWorked(arraysColl.createIndex({[path]: 1}));
        assert.commandWorked(noArraysColl.createIndex({[path]: 1}));
    }
}

function pipelineDoesNotViolateDataAssumptions(
    getQuery,
    testHelpers,
    {arraysDocs, noArraysDocs, indexPaths},
) {
    setUpCollections(arraysDocs, noArraysDocs, indexPaths);
    const queries = getDifferentlyShapedQueries(getQuery, testHelpers);

    for (const {pipeline, options} of queries) {
        for (const collection of [arraysColl, noArraysColl]) {
            try {
                collection.aggregate(pipeline, options).toArray();
            } catch (e) {
                if (
                    e.code === kTypeValidationFailed ||
                    e.code === kLegacyArraynessValidationFailed
                ) {
                    return {
                        passed: false,
                        message:
                            "A path violated the dependency graph's inferred type constraints.",
                        collection: collection.getName(),
                        query: {pipeline, options},
                        error: e,
                        explain: collection.explain().aggregate(pipeline, options),
                    };
                }
                return {
                    passed: false,
                    message: "Pipeline failed with an unexpected error.",
                    collection: collection.getName(),
                    query: {pipeline, options},
                    error: e,
                };
            }
        }
    }

    return {passed: true};
}

/*
 * Keep both validation datasets and the index paths in the workload, so shrinking can reduce
 * those inputs as well as the pipelines. The harness's collection model is only a placeholder,
 * since the test queries the two validation collections itself.
 */
try {
    const runTest = () =>
        testProperty(
            pipelineDoesNotViolateDataAssumptions,
            {experimentColl: db.dependency_graph_pbt},
            makeWorkloadModel({
                collModel: fc.constant({docs: [{}]}),
                aggModel,
                numQueriesPerRun,
                extraParamsModel: fc.record({
                    arraysDocs: arraysDocsModel,
                    noArraysDocs: noArraysDocsModel,
                    indexPaths: indexPathsModel,
                }),
            }),
            numRuns,
        );
    runWithKnobs(db, () => runTest(), {internalQueryFrameworkControl: "forceClassicEngine"});
} finally {
    arraysColl.drop();
    noArraysColl.drop();
}
