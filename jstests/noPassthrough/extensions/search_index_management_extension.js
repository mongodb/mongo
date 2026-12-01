/**
 * Tests the search index management extension, which replaces the built-in createSearchIndexes,
 * updateSearchIndex, and dropSearchIndex commands and the $listSearchIndexes stage. The extension
 * mirrors the built-ins in every way except that it handles the manageSearchIndex request with an
 * in-process mock of the search index management server, which keeps each node's search indexes in
 * memory.
 *
 * @tags: [featureFlagExtensionsAPI, featureFlagExtensionsInsideHybridSearch]
 */
import {assertArrayEq} from "jstests/aggregation/extras/utils.js";
import {getAggPlanStages} from "jstests/libs/query/analyze_plan.js";
import {describe, it} from "jstests/libs/mochalite.js";
import {
    checkPlatformCompatibleWithExtensions,
    withExtensions,
} from "jstests/noPassthrough/libs/extension_helpers.js";

checkPlatformCompatibleWithExtensions();

const kSearchIndexManagementExtension = {
    "libsearch_index_management_extension.so": {
        searchIndexManagementHostAndPort: "localhost:27017",
    },
};
const kDefinition = {mappings: {dynamic: true}};
const kNewDefinition = {mappings: {dynamic: false, fields: {a: {type: "string"}}}};

const kTimeseriesErrorCodes = [10840700, 10840701, 13717000, 13717001];
const kMockInvalidTypeCode = ErrorCodes.InvalidOptions;
const kMockDuplicateIndexCode = ErrorCodes.IndexAlreadyExists;
const kMockIndexNotFoundCode = ErrorCodes.IndexNotFound;

function withSearchIndexExtension(
    testFn,
    {topologies = ["standalone", "sharded"], options = {}} = {},
) {
    withExtensions(
        kSearchIndexManagementExtension,
        testFn,
        topologies,
        {},
        Object.deepMerge(
            {
                setParameter: {
                    featureFlagExtensionCommands: true,
                    featureFlagExtensionSearchIndexManagement: true,
                },
            },
            options,
        ),
    );
}

// TODO SERVER-138475: $listSearchIndexes on a router cannot see the target's search indexes until
// the host resolves the target for the extension stage. Remove this and check the listed indexes on
// every topology.
function canListSearchIndexes(shardingTest) {
    return shardingTest === null;
}

function makeAssertListed(shardingTest) {
    return canListSearchIndexes(shardingTest) ? assertListed : () => {};
}

function listSearchIndexes(coll, spec = {}) {
    return coll.aggregate([{$listSearchIndexes: spec}]).toArray();
}

/*
 * 'expected' is a list of {id, name, type, definition}.
 */
function assertListed(coll, expected, spec = {}) {
    const listed = listSearchIndexes(coll, spec);
    for (const index of listed) {
        assert.eq(index.status, "READY", {index});
        assert.eq(index.queryable, true, {index});
    }
    assertArrayEq({
        actual: listed.map(({id, name, type, latestDefinition}) => ({
            id,
            name,
            type,
            definition: latestDefinition,
        })),
        expected,
        extraErrorMsg: tojson({spec}),
    });
}

function searchIndexCommands(target) {
    return [
        {createSearchIndexes: target, indexes: [{definition: kDefinition}]},
        {updateSearchIndex: target, name: "default", definition: kDefinition},
        {dropSearchIndex: target, name: "default"},
    ];
}

function createSearchIndexes(db, collName, indexes) {
    return assert.commandWorked(db.runCommand({createSearchIndexes: collName, indexes}))
        .indexesCreated;
}

function testIndexLifecycle(conn, shardingTest) {
    const db = conn.getDB(jsTestName() + "_lifecycle");
    const coll = db.lifecycle;
    assert.commandWorked(db.createCollection(coll.getName()));
    const assertListedIfSupported = makeAssertListed(shardingTest);

    // An index without a name is named 'default', and one without a type is a 'search' index.
    const created = createSearchIndexes(db, coll.getName(), [
        {name: "a", definition: kDefinition},
        {definition: kDefinition, type: "vectorSearch"},
    ]);
    assert.eq(
        created.map((index) => index.name),
        ["a", "default"],
        {created},
    );
    const [idA, idDefault] = created.map((index) => index.id);
    assert.neq(idA, idDefault, {created});

    const indexA = {id: idA, name: "a", type: "search", definition: kDefinition};
    const indexDefault = {
        id: idDefault,
        name: "default",
        type: "vectorSearch",
        definition: kDefinition,
    };
    assertListedIfSupported(coll, [indexA, indexDefault]);
    assertListedIfSupported(coll, [indexA], {name: "a"});
    assertListedIfSupported(coll, [indexDefault], {id: idDefault});
    assertListedIfSupported(coll, [], {name: "missing"});

    assert.commandWorked(
        db.runCommand({updateSearchIndex: coll.getName(), name: "a", definition: kNewDefinition}),
    );
    assert.commandWorked(
        db.runCommand({
            updateSearchIndex: coll.getName(),
            id: idDefault,
            definition: kNewDefinition,
        }),
    );
    assertListedIfSupported(coll, [
        {...indexA, definition: kNewDefinition},
        {...indexDefault, definition: kNewDefinition},
    ]);

    assert.commandWorked(db.runCommand({dropSearchIndex: coll.getName(), id: idDefault}));
    assertListedIfSupported(coll, [{...indexA, definition: kNewDefinition}]);
    assert.commandWorked(db.runCommand({dropSearchIndex: coll.getName(), name: "a"}));
    assertListedIfSupported(coll, []);

    // Search indexes belong to the collection's UUID, so a dropped and recreated collection has
    // none of its old indexes.
    createSearchIndexes(db, coll.getName(), [{name: "a", definition: kDefinition}]);
    assert(coll.drop());
    assert.commandWorked(db.createCollection(coll.getName()));
    assertListedIfSupported(coll, []);
    createSearchIndexes(db, coll.getName(), [{name: "a", definition: kDefinition}]);
}

function testRequestValidation(conn) {
    const db = conn.getDB(jsTestName() + "_validation");
    const collName = "validation";
    assert.commandWorked(db.createCollection(collName));

    // The request is validated before the target is checked, so a missing collection gets the same
    // errors.
    for (const target of [collName, "missing"]) {
        const malformedRequests = [
            [{createSearchIndexes: target}, 40414],
            [{createSearchIndexes: target, indexes: {}}, ErrorCodes.TypeMismatch],
            [{createSearchIndexes: target, indexes: [1]}, ErrorCodes.TypeMismatch],
            [{createSearchIndexes: target, indexes: [{name: "a"}]}, 40414],
            [{createSearchIndexes: target, indexes: [{definition: 1}]}, ErrorCodes.TypeMismatch],
            [
                {createSearchIndexes: target, indexes: [{name: 1, definition: kDefinition}]},
                ErrorCodes.TypeMismatch,
            ],
            [
                {createSearchIndexes: target, indexes: [{type: 1, definition: kDefinition}]},
                ErrorCodes.TypeMismatch,
            ],
            [
                {createSearchIndexes: target, indexes: [{definition: kDefinition, unknown: 1}]},
                40415,
            ],
            [{updateSearchIndex: target, name: "a"}, 40414],
            [{updateSearchIndex: target, name: "a", definition: 1}, ErrorCodes.TypeMismatch],
            [{updateSearchIndex: target, definition: kDefinition}, ErrorCodes.InvalidOptions],
            [
                {updateSearchIndex: target, name: "a", id: "b", definition: kDefinition},
                ErrorCodes.InvalidOptions,
            ],
            [
                {updateSearchIndex: target, name: 1, definition: kDefinition},
                ErrorCodes.TypeMismatch,
            ],
            [{dropSearchIndex: target, name: "a", id: "b"}, ErrorCodes.InvalidOptions],
            [{dropSearchIndex: target, id: 1}, ErrorCodes.TypeMismatch],
            [
                {createSearchIndexes: target, indexes: [{definition: kDefinition}], unknown: 1},
                40415,
            ],
            [{updateSearchIndex: target, name: "a", definition: kDefinition, unknown: 1}, 40415],
            [{dropSearchIndex: target, name: "a", unknown: 1}, 40415],
            [{createSearchIndexes: target, indexes: null}, 40414],
            [{createSearchIndexes: target, indexes: [{name: "a", definition: undefined}]}, 40414],
            [{updateSearchIndex: target, name: "a", definition: null}, 40414],
            [
                {updateSearchIndex: target, name: null, id: undefined, definition: kDefinition},
                ErrorCodes.InvalidOptions,
            ],
        ];
        for (const [cmd, code] of malformedRequests) {
            assert.commandFailedWithCode(db.runCommand(cmd), code, {cmd});
        }
    }

    // Generic arguments are accepted alongside the command's own fields.
    assert.commandWorked(
        db.runCommand({
            createSearchIndexes: collName,
            indexes: [{name: "generic", definition: kDefinition}],
            comment: "generic arguments",
            maxTimeMS: 60 * 1000,
            tracking_info: {},
        }),
    );
    assert.commandWorked(
        db.runCommand({dropSearchIndex: collName, name: "generic", comment: "generic arguments"}),
    );

    // Null and undefined optional fields are ignored.
    assert.commandWorked(
        db.runCommand({
            createSearchIndexes: collName,
            indexes: [{name: "nullish", definition: kDefinition, type: null}],
        }),
    );
    assert.commandWorked(
        db.runCommand({
            updateSearchIndex: collName,
            name: "nullish",
            id: null,
            definition: kNewDefinition,
        }),
    );
    assert.commandWorked(
        db.runCommand({dropSearchIndex: collName, name: "nullish", id: undefined}),
    );

    createSearchIndexes(db, collName, [{name: "a", definition: kDefinition}]);
    const rejectedRequests = [
        [
            {createSearchIndexes: collName, indexes: [{name: "a", definition: kDefinition}]},
            kMockDuplicateIndexCode,
        ],
        [
            {
                createSearchIndexes: collName,
                indexes: [
                    {name: "b", definition: kDefinition},
                    {name: "b", definition: kDefinition},
                ],
            },
            kMockDuplicateIndexCode,
        ],
        [
            {createSearchIndexes: collName, indexes: [{definition: kDefinition, type: "unknown"}]},
            kMockInvalidTypeCode,
        ],
        [
            {updateSearchIndex: collName, name: "missing", definition: kDefinition},
            kMockIndexNotFoundCode,
        ],
        [
            {updateSearchIndex: collName, id: "missing", definition: kDefinition},
            kMockIndexNotFoundCode,
        ],
        [{dropSearchIndex: collName, name: "missing"}, kMockIndexNotFoundCode],
        [{dropSearchIndex: collName}, ErrorCodes.InvalidOptions],
    ];
    for (const [cmd, code] of rejectedRequests) {
        assert.commandFailedWithCode(db.runCommand(cmd), code, {cmd});
    }

    // A rejected request creates nothing, even for the valid indexes in a batch.
    assert.commandWorked(
        db.runCommand({
            createSearchIndexes: collName,
            indexes: [{name: "b", definition: kDefinition}],
        }),
    );
}

function testMissingTarget(conn) {
    const db = conn.getDB(jsTestName() + "_missingTarget");
    assert.commandWorked(db.createView("viewOnMissing", "missing", []));
    const missingDb = conn.getDB(jsTestName() + "_missing");

    // The error names the target the user specified, even for a view.
    for (const [testDb, target] of [
        [db, "missing"],
        [db, "viewOnMissing"],
        [missingDb, "coll"],
    ]) {
        for (const cmd of searchIndexCommands(target)) {
            const res = assert.commandFailedWithCode(
                testDb.runCommand(cmd),
                ErrorCodes.NamespaceNotFound,
                {cmd},
            );
            assert(
                res.errmsg.includes(`Collection '${testDb.getName()}.${target}' does not exist.`),
                "unexpected error message",
                {cmd, res},
            );
        }

        assert.eq(listSearchIndexes(testDb[target]), []);
    }
}

function testViews(conn, shardingTest) {
    const db = conn.getDB(jsTestName() + "_views");
    const coll = db.coll;
    assert.commandWorked(db.createCollection(coll.getName()));
    assert.commandWorked(
        db.createView("view", coll.getName(), [{$match: {$expr: {$eq: ["$a", 1]}}}]),
    );
    assert.commandWorked(db.createView("viewOnView", "view", [{$set: {b: 1}}]));
    const assertListedIfSupported = makeAssertListed(shardingTest);

    // Indexes on a collection and on views over it are independent: each is listed only through
    // the namespace it was created on, so the same name can be used on each.
    const indexes = {};
    for (const target of [coll.getName(), "view", "viewOnView"]) {
        const [created] = createSearchIndexes(db, target, [{definition: kDefinition}]);
        indexes[target] = {
            id: created.id,
            name: "default",
            type: "search",
            definition: kDefinition,
        };
    }
    for (const target of [coll.getName(), "view", "viewOnView"]) {
        assertListedIfSupported(db[target], [indexes[target]]);
    }

    assert.commandWorked(
        db.runCommand({updateSearchIndex: "view", name: "default", definition: kNewDefinition}),
    );
    assertListedIfSupported(db.view, [{...indexes.view, definition: kNewDefinition}]);
    assertListedIfSupported(coll, [indexes[coll.getName()]]);
    assert.commandWorked(db.runCommand({dropSearchIndex: "view", name: "default"}));
    assertListedIfSupported(db.view, []);
    assertListedIfSupported(db.viewOnView, [indexes.viewOnView]);

    // A view is rejected if any view in its chain is incompatible.
    const invalidViewPipelines = [
        [[{$project: {a: 1}}], 10623000],
        [[{$match: {a: 1}}], 10623001],
        [[{$set: {_id: 1}}], 10623002],
        [[{$addFields: {x: {$rand: {}}}}], 10623003],
        [[{$set: {x: "$$NOW"}}], 10623004],
        [[{$set: {x: {$let: {vars: {CURRENT: "$a"}, in: "$a"}}}}], 10623005],
    ];
    for (const [i, [pipeline, code]] of invalidViewPipelines.entries()) {
        const viewName = `invalidView${i}`;
        assert.commandWorked(db.createView(viewName, coll.getName(), pipeline));
        const viewOnInvalidView = `viewOnInvalidView${i}`;
        assert.commandWorked(db.createView(viewOnInvalidView, viewName, []));
        for (const target of [viewName, viewOnInvalidView]) {
            for (const cmd of searchIndexCommands(target)) {
                assert.commandFailedWithCode(db.runCommand(cmd), code, {cmd, pipeline});
            }

            // $listSearchIndexes does not validate the view's pipeline.
            if (canListSearchIndexes(shardingTest)) {
                assert.eq(listSearchIndexes(db[target]), [], {target, pipeline});
            }
        }
    }
}

function testTimeseries(conn) {
    const db = conn.getDB(jsTestName() + "_timeseries");
    assert.commandWorked(db.createCollection("ts", {timeseries: {timeField: "t"}}));
    assert.commandWorked(db.createView("viewOnTs", "ts", []));
    assert.commandWorked(db.createView("viewOnViewOnTs", "viewOnTs", []));

    for (const target of ["ts", "viewOnTs", "viewOnViewOnTs"]) {
        for (const cmd of searchIndexCommands(target)) {
            assert.commandFailedWithCode(db.runCommand(cmd), kTimeseriesErrorCodes, {cmd});
        }

        assert.eq(listSearchIndexes(db[target]), [], {target});
    }
}

function testListSearchIndexesStage(conn, shardingTest) {
    const db = conn.getDB(jsTestName() + "_stage");
    const coll = db.stage;
    assert.commandWorked(db.createCollection(coll.getName()));
    createSearchIndexes(db, coll.getName(), [
        {name: "a", definition: kDefinition},
        {name: "b", definition: kDefinition},
        {name: "c", definition: kDefinition},
    ]);

    for (const [spec, code] of [
        [{id: "a", name: "b"}, ErrorCodes.InvalidOptions],
        [{unknown: 1}, 40415],
        [{name: 1}, ErrorCodes.TypeMismatch],
        [{id: 1}, ErrorCodes.TypeMismatch],
    ]) {
        assert.throwsWithCode(() => listSearchIndexes(coll, spec), code, [], {spec});
    }
    assert.throws(() => coll.aggregate([{$listSearchIndexes: 1}]).toArray());

    // The stage must be first in the pipeline, and is not allowed in $facet.
    assert.throwsWithCode(
        () => coll.aggregate([{$match: {}}, {$listSearchIndexes: {}}]).toArray(),
        40602,
    );
    assert.throwsWithCode(
        () => coll.aggregate([{$facet: {indexes: [{$listSearchIndexes: {}}]}}]).toArray(),
        40600,
    );

    if (!canListSearchIndexes(shardingTest)) {
        return;
    }

    // Null and undefined selectors are ignored.
    assert.eq(
        listSearchIndexes(coll, {name: "a", id: null}).map((index) => index.name),
        ["a"],
    );
    assert.eq(listSearchIndexes(coll, {name: undefined}).length, 3);

    // Results can span several batches.
    assert.eq(coll.aggregate([{$listSearchIndexes: {}}], {cursor: {batchSize: 1}}).itcount(), 3);

    assert.eq(
        coll
            .aggregate([
                {$listSearchIndexes: {}},
                {$match: {name: {$ne: "b"}}},
                {$project: {_id: 0, name: 1}},
            ])
            .toArray(),
        [{name: "a"}, {name: "c"}],
    );

    // Explain reports the stage's specification without listing the indexes.
    const explain = coll.explain().aggregate([{$listSearchIndexes: {name: "a"}}]);
    const stages = getAggPlanStages(explain, "$listSearchIndexes");
    assert.eq(stages.length, 1, {explain});
    assert.eq(stages[0].$listSearchIndexes, {name: "a"}, {explain});
}

function testListSearchIndexesAuth(conn) {
    const admin = conn.getDB("admin");
    admin.createUser({user: "adminUser", pwd: "pwd", roles: ["root"]});
    assert(admin.auth("adminUser", "pwd"));

    const db = conn.getDB(jsTestName());
    const coll = db.searchIndexAuth;
    assert.commandWorked(db.createCollection(coll.getName()));
    createSearchIndexes(db, coll.getName(), [{name: "a", definition: kDefinition}]);

    db.createRole({
        role: "listOnDatabase",
        privileges: [
            {resource: {db: db.getName(), collection: ""}, actions: ["listSearchIndexes"]},
        ],
        roles: [],
    });
    db.createRole({
        role: "listOnCollection",
        privileges: [
            {
                resource: {db: db.getName(), collection: coll.getName()},
                actions: ["listSearchIndexes"],
            },
        ],
        roles: [],
    });
    db.createUser({user: "listOnDatabaseUser", pwd: "pwd", roles: ["listOnDatabase"]});
    db.createUser({user: "listOnCollectionUser", pwd: "pwd", roles: ["listOnCollection"]});
    db.createUser({user: "readUser", pwd: "pwd", roles: ["read"]});
    db.createUser({user: "noPrivilegesUser", pwd: "pwd", roles: []});
    admin.logout();

    function asUser(user, fn) {
        assert(db.auth(user, "pwd"));
        try {
            fn();
        } finally {
            db.logout();
        }
    }

    for (const user of ["listOnDatabaseUser", "readUser"]) {
        asUser(user, () => {
            assert.eq(
                listSearchIndexes(coll).map((index) => index.name),
                ["a"],
                {user},
            );
        });
    }
    for (const user of ["listOnCollectionUser", "noPrivilegesUser"]) {
        asUser(user, () => {
            assert.throwsWithCode(() => listSearchIndexes(coll), ErrorCodes.Unauthorized, [], {
                user,
            });
        });
    }
}

// These cases share one cluster per topology. Each uses its own database, and the mock keeps each
// collection's search indexes separately, so they do not affect each other.
const kSharedClusterCases = [
    ["search index commands create, update, and drop search indexes", testIndexLifecycle],
    ["search index commands reject malformed and invalid requests", testRequestValidation],
    ["search index commands reject a target that does not exist", testMissingTarget],
    ["search index commands manage search indexes on views", testViews],
    ["search index commands reject timeseries collections and views on them", testTimeseries],
    [
        "$listSearchIndexes validates its specification and placement, and lists indexes",
        testListSearchIndexesStage,
    ],
];

describe("search index management extension", function () {
    for (const topology of ["standalone", "sharded"]) {
        it(`manages and lists search indexes on a ${topology} topology`, function () {
            withSearchIndexExtension(
                (conn, shardingTest) => {
                    for (const [title, testFn] of kSharedClusterCases) {
                        jsTest.log.info("Running case", {title, topology});
                        testFn(conn, shardingTest);
                    }
                },
                {topologies: [topology]},
            );
        });
    }

    describe("$listSearchIndexes stage", function () {
        it("requires listSearchIndexes on the database", function () {
            withSearchIndexExtension(testListSearchIndexesAuth, {
                topologies: ["standalone"],
                options: {auth: ""},
            });
        });

        // TODO SERVER-138475: Enable once the host resolves the target of $listSearchIndexes in a
        // subpipeline.
        it.skip("lists the indexes of the collection in a $unionWith subpipeline", function () {
            withSearchIndexExtension(
                (conn) => {
                    const db = conn.getDB(jsTestName());
                    assert.commandWorked(db.createCollection("outer"));
                    assert.commandWorked(db.createCollection("inner"));
                    createSearchIndexes(db, "inner", [{name: "a", definition: kDefinition}]);
                    const results = db.outer
                        .aggregate([
                            {$unionWith: {coll: "inner", pipeline: [{$listSearchIndexes: {}}]}},
                        ])
                        .toArray();
                    assert.eq(
                        results.map((index) => index.name),
                        ["a"],
                        {results},
                    );
                },
                {topologies: ["standalone"]},
            );
        });

        // TODO SERVER-138475: Enable once the host resolves the target of $listSearchIndexes in a
        // subpipeline.
        it.skip("lists the indexes of the collection in a $lookup subpipeline", function () {
            withSearchIndexExtension(
                (conn) => {
                    const db = conn.getDB(jsTestName());
                    assert.commandWorked(db.outer.insert({_id: 0}));
                    assert.commandWorked(db.createCollection("inner"));
                    createSearchIndexes(db, "inner", [{name: "a", definition: kDefinition}]);
                    const results = db.outer
                        .aggregate([
                            {
                                $lookup: {
                                    from: "inner",
                                    pipeline: [{$listSearchIndexes: {}}],
                                    as: "indexes",
                                },
                            },
                        ])
                        .toArray();
                    assert.eq(
                        results[0].indexes.map((index) => index.name),
                        ["a"],
                        {results},
                    );
                },
                {topologies: ["standalone"]},
            );
        });
    });
});
