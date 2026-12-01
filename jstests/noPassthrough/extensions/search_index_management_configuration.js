/**
 * Tests the extension $listSearchIndexes on nodes with and without search index management
 * configured. The extension checks its configuration when the stage is parsed, before validating the
 * specification, so on an unconfigured node it fails with SearchNotEnabled on every path that
 * reaches the stage. The built-in stage skips that check when parsing without executing, which is
 * asserted where the two implementations diverge or agree.
 *
 * @tags: [featureFlagExtensionsAPI, featureFlagExtensionCommands]
 */
import {describe, it} from "jstests/libs/mochalite.js";
import {
    getQueryStatsServerParameters,
    getQueryStatsWithTransform,
    resetQueryStatsStore,
} from "jstests/libs/query/query_stats_utils.js";
import {
    checkPlatformCompatibleWithExtensions,
    withExtensions,
} from "jstests/noPassthrough/libs/extension_helpers.js";

checkPlatformCompatibleWithExtensions();

const kMockHost = "localhost:27017";
const kSearchIndexManagementLib = "libsearch_index_management_extension.so";
// Loaded for $addFieldsMatch, which desugars.
const kDesugarLib = "libadd_fields_match_mongo_extension.so";

const kCollName = jsTestName();
const kForeignCollName = "foreign";

const kBare = [{$listSearchIndexes: {}}];
const kWithMatch = [{$listSearchIndexes: {}}, {$match: {}}];
const kMalformed = [{$listSearchIndexes: {name: "x", id: "y"}}];
const kDesugarable = [
    {$listSearchIndexes: {}},
    {$addFieldsMatch: {field: "a", value: 1, filter: true}},
];

/*
 * Runs 'testFn' on 'topology' with the extension or the built-in $listSearchIndexes, and with search
 * index management configured or not.
 */
function withListSearchIndexes({extension, configured, topology = "standalone"}, testFn) {
    const extensionOptions =
        configured && extension ? {searchIndexManagementHostAndPort: kMockHost} : {};
    const setParameter = {
        ...getQueryStatsServerParameters().setParameter,
        featureFlagQueryStatsErrors: true,
        featureFlagExtensionCommands: true,
        featureFlagExtensionSearchIndexManagement: extension,
    };
    if (configured && !extension) {
        setParameter.searchIndexManagementHostAndPort = kMockHost;
    }

    withExtensions(
        {[kSearchIndexManagementLib]: extensionOptions, [kDesugarLib]: {}},
        (conn, shardingTest) => {
            const db = conn.getDB(jsTestName());
            assert.commandWorked(db.createCollection(kCollName));
            assert.commandWorked(db[kForeignCollName].insert({_id: 0}));
            testFn(db, shardingTest);
        },
        [topology],
        {},
        {setParameter},
    );
}

function aggCmd(pipeline, collName = kCollName) {
    return {aggregate: collName, pipeline, cursor: {}};
}

function explainCmd(pipeline, verbosity) {
    return {explain: aggCmd(pipeline), verbosity};
}

/*
 * Commands that reach $listSearchIndexes, which succeed if and only if the node is configured.
 */
const kConfigDependentCmds = {
    "bare": aggCmd(kBare),
    "followed by $match": aggCmd(kWithMatch),
    "explain queryPlanner": explainCmd(kBare, "queryPlanner"),
    "explain executionStats, followed by $match": explainCmd(kWithMatch, "executionStats"),
    "in a $lookup subpipeline": aggCmd(
        [{$lookup: {from: kCollName, pipeline: kBare, as: "indexes"}}],
        kForeignCollName,
    ),
    "in a $unionWith subpipeline": aggCmd(
        [{$unionWith: {coll: kCollName, pipeline: kBare}}],
        kForeignCollName,
    ),
};

/*
 * The search index management commands, which also require the node to be configured.
 */
const kSearchIndexCommands = {
    createSearchIndexes: {
        createSearchIndexes: kCollName,
        indexes: [{name: "a", definition: {mappings: {dynamic: true}}}],
    },
    updateSearchIndex: {
        updateSearchIndex: kCollName,
        name: "a",
        definition: {mappings: {dynamic: true}},
    },
    dropSearchIndex: {dropSearchIndex: kCollName, name: "a"},
};

function runPipelineUpdate(db) {
    return db.runCommand({update: kCollName, updates: [{q: {}, u: kBare}]});
}

function assertNotAllowedInUpdate(db) {
    const res = assert.commandFailedWithCode(runPipelineUpdate(db), ErrorCodes.InvalidOptions);
    const errmsg = res.writeErrors ? res.writeErrors[0].errmsg : res.errmsg;
    assert(errmsg.includes("is not allowed to be used within an update"), res);
}

/*
 * Runs 'pipeline' with a fresh query stats store and returns the pipelines of the recorded
 * $listSearchIndexes query shapes.
 */
function runAndGetShapes(db, pipeline, {expectedCode, transformIdentifiers = false} = {}) {
    resetQueryStatsStore(db.getMongo(), "1MB");
    const res = db.runCommand(aggCmd(pipeline));
    if (expectedCode) {
        assert.commandFailedWithCode(res, expectedCode);
    } else {
        assert.commandWorked(res);
    }
    // Transforming identifiers hashes the collection name, so it cannot be filtered on.
    const collName = transformIdentifiers ? undefined : kCollName;
    return getQueryStatsWithTransform(db.getMongo(), {}, {collName, transformIdentifiers})
        .map((entry) => entry.key.queryShape.pipeline)
        .filter((shape) => shape[0].hasOwnProperty("$listSearchIndexes"));
}

describe("extension $listSearchIndexes on a configured node", function () {
    it("runs on mongod", function () {
        withListSearchIndexes({extension: true, configured: true}, (db) => {
            assert.commandWorked(
                db.runCommand({
                    createSearchIndexes: kCollName,
                    indexes: [{name: "a", definition: {mappings: {dynamic: true}}}],
                }),
            );
            const listed = db[kCollName].aggregate(kBare).toArray();
            assert.eq(
                listed.map((index) => index.name),
                ["a"],
                listed,
            );

            for (const [desc, cmd] of Object.entries(kConfigDependentCmds)) {
                assert.commandWorked(db.runCommand(cmd), desc);
            }
        });
    });

    it("runs on mongos", function () {
        withListSearchIndexes({extension: true, configured: true, topology: "sharded"}, (db) => {
            assert.commandWorked(db.runCommand(aggCmd(kBare)));
        });
    });

    it("rejects a pipeline-style update and a malformed spec like the built-in", function () {
        withListSearchIndexes({extension: true, configured: true}, (db) => {
            assertNotAllowedInUpdate(db);
            assert.commandFailedWithCode(
                db.runCommand(aggCmd(kMalformed)),
                ErrorCodes.InvalidOptions,
            );
        });
        withListSearchIndexes({extension: false, configured: true}, assertNotAllowedInUpdate);
    });

    it("registers query shapes and emits them from $queryStats", function () {
        withListSearchIndexes({extension: true, configured: true}, (db) => {
            assert.eq(runAndGetShapes(db, kBare), [kBare]);

            const [desugarableShape] = runAndGetShapes(db, kDesugarable);
            assert.eq(desugarableShape.length, 2, desugarableShape);
            assert.eq(desugarableShape[0], kBare[0], desugarableShape);

            // Reading $queryStats re-parses the stored shape, and anonymizes the index name.
            const [anonymizedShape] = runAndGetShapes(db, [{$listSearchIndexes: {name: "a"}}], {
                transformIdentifiers: true,
            });
            const {name} = anonymizedShape[0].$listSearchIndexes;
            assert.eq(typeof name, "string", anonymizedShape);
            assert.neq(name, "a", anonymizedShape);
        });
    });
});

describe("extension $listSearchIndexes on an unconfigured node", function () {
    it("fails with SearchNotEnabled on every path that reaches the stage on mongod", function () {
        withListSearchIndexes({extension: true, configured: false}, (db) => {
            const cmds = {...kConfigDependentCmds, "malformed spec": aggCmd(kMalformed)};
            for (const [desc, cmd] of Object.entries(cmds)) {
                assert.commandFailedWithCode(db.runCommand(cmd), ErrorCodes.SearchNotEnabled, desc);
            }

            // The built-in fails with InvalidOptions instead, as it skips the check while parsing an
            // update pipeline.
            assert.commandFailedWithCode(runPipelineUpdate(db), ErrorCodes.SearchNotEnabled);
        });
        withListSearchIndexes({extension: false, configured: false}, assertNotAllowedInUpdate);
    });

    it("fails the search index commands with SearchNotEnabled on mongod", function () {
        // The extension and the built-in both check configuration on every command path.
        for (const extension of [true, false]) {
            withListSearchIndexes({extension, configured: false}, (db) => {
                for (const [desc, cmd] of Object.entries(kSearchIndexCommands)) {
                    assert.commandFailedWithCode(db.runCommand(cmd), ErrorCodes.SearchNotEnabled, {
                        desc,
                        extension,
                    });
                }
            });
        }
    });

    it("fails with SearchNotEnabled on mongos and on a shard", function () {
        withListSearchIndexes(
            {extension: true, configured: false, topology: "sharded"},
            (db, shardingTest) => {
                assert.commandFailedWithCode(
                    db.runCommand(aggCmd(kBare)),
                    ErrorCodes.SearchNotEnabled,
                );
                const shardDB = shardingTest.rs0.getPrimary().getDB(db.getName());
                assert.commandFailedWithCode(
                    shardDB.runCommand(aggCmd(kBare)),
                    ErrorCodes.SearchNotEnabled,
                );
            },
        );
    });

    it("registers no query shape, unlike the built-in with a desugarable pipeline", function () {
        withListSearchIndexes({extension: true, configured: false}, (db) => {
            for (const pipeline of [kBare, kDesugarable]) {
                assert.eq(
                    runAndGetShapes(db, pipeline, {expectedCode: ErrorCodes.SearchNotEnabled}),
                    [],
                );
            }
        });

        // The built-in registers the desugarable pipeline's shape from the pre-desugar parse, which
        // skips the configuration check.
        withListSearchIndexes({extension: false, configured: false}, (db) => {
            assert.eq(runAndGetShapes(db, kBare, {expectedCode: ErrorCodes.SearchNotEnabled}), []);
            const [desugarableShape] = runAndGetShapes(db, kDesugarable, {
                expectedCode: ErrorCodes.SearchNotEnabled,
            });
            assert.eq(desugarableShape[0], kBare[0], desugarableShape);
        });
    });
});
