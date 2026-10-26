/**
 * Tests that hybrid search stages ($rankFusion/$scoreFusion) require the "find" privilege on the
 * aggregation namespace even when the pipeline begins with an initial source ($indexStats), which
 * suppresses the implicit "find" privilege.
 *
 * Hybrid search desugars into $unionWith stages that re-read the collection, so a missing "find"
 * requirement would let a user with only statistics privileges read documents.
 *
 * @tags: [
 *   requires_fcv_90,
 * ]
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";

const conn = MongoRunner.runMongod({auth: ""});
const testdb = conn.getDB("test");
const collName = "coll";

const scoreFusion = {
    $scoreFusion: {
        input: {
            pipelines: {
                a: [{$score: {score: {$const: 1}}}],
                b: [{$score: {score: {$const: 2}}}],
            },
            normalization: "none",
        },
    },
};
const rankFusion = {
    $rankFusion: {
        input: {
            pipelines: {
                a: [{$sort: {secret: 1}}, {$limit: 10}],
                b: [{$sort: {_id: 1}}, {$limit: 10}],
            },
        },
    },
};

describe("hybrid search after an initial source requires find", function () {
    before(function () {
        const admindb = conn.getDB("admin");
        admindb.createUser({user: "admin", pwd: "admin", roles: ["root"]});
        assert(admindb.auth("admin", "admin"));

        assert.commandWorked(
            testdb.coll.insertMany([
                {_id: 1, secret: "a"},
                {_id: 2, secret: "b"},
            ]),
        );
        assert.commandWorked(testdb.coll.createIndex({secret: 1}));

        // A role with ONLY statistics privileges on the collection: no "find" anywhere.
        testdb.createRole({
            role: "statsOnly",
            privileges: [{resource: {db: "test", collection: collName}, actions: ["indexStats"]}],
            roles: [],
        });
        testdb.createUser({user: "stats", pwd: "stats", roles: [{role: "statsOnly", db: "test"}]});
    });

    after(function () {
        MongoRunner.stopMongod(conn);
    });

    it("rejects $indexStats followed by hybrid search in a $facet branch without find", function () {
        const statsConn = new Mongo(conn.host);
        const statsDb = statsConn.getDB("test");
        assert(statsDb.auth("stats", "stats"));

        // Sanity: the stats-only user can run $indexStats but not read documents.
        assert.commandWorked(
            statsDb.runCommand({aggregate: collName, pipeline: [{$indexStats: {}}], cursor: {}}),
        );
        assert.commandFailedWithCode(
            statsDb.runCommand({aggregate: collName, pipeline: [{$match: {}}], cursor: {}}),
            ErrorCodes.Unauthorized,
        );

        // The regression: hybrid search nested in a $facet branch must require "find" on the
        // collection, even though the outer pipeline starts with $indexStats.
        for (const hybridStage of [scoreFusion, rankFusion]) {
            assert.commandFailedWithCode(
                statsDb.runCommand({
                    aggregate: collName,
                    pipeline: [{$indexStats: {}}, {$facet: {x: [hybridStage]}}],
                    cursor: {},
                }),
                ErrorCodes.Unauthorized,
                "expected authz failure for " + tojson(hybridStage),
            );
        }
    });

    it("still allows the same pipelines for a user with find", function () {
        // Control: with read privileges the facet-wrapped hybrid search runs.
        for (const hybridStage of [scoreFusion, rankFusion]) {
            assert.commandWorked(
                testdb.runCommand({
                    aggregate: collName,
                    pipeline: [{$indexStats: {}}, {$facet: {x: [hybridStage]}}],
                    cursor: {},
                }),
                "expected success for " + tojson(hybridStage),
            );
        }
    });
});
