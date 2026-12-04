/**
 * Tests that $search queries that set '$$SEARCH_META' succeed on unsharded collections on sharded
 * clusters even with a stage in the pipeline that can't be passed to the shards (like $out).
 *
 * @tags: [
 *   requires_sharding,
 *   assumes_unsharded_collection,
 * ]
 */

import {getShardNames} from "jstests/libs/cluster_helpers/sharded_cluster_fixture_helpers.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {createSearchIndex, dropSearchIndex} from "jstests/libs/query_integration_search/search.js";

const testDb = db.getSiblingDB(jsTestName());
const collName = jsTestName();
const testColl = testDb.getCollection(collName);

const foreignCollName = jsTestName() + "_output";
const foreignColl = testDb.getCollection(foreignCollName);

const indexName = jsTestName() + "_index";
const searchQuery = {index: indexName, exists: {path: "x"}, count: {type: "total"}};
const expectedMeta = {count: {total: NumberLong(4)}};

describe("$search with $$SEARCH_META and $out on unsharded collection", function () {
    before(function () {
        const shardNames = getShardNames(testDb.getMongo());
        assert.gte(shardNames.length, 2, "Test requires at least 2 shards");

        // Put the unsharded collection on the second shard so mongos has to route to a non-default
        // shard.
        assert.commandWorked(
            testDb.adminCommand({enableSharding: testDb.getName(), primaryShard: shardNames[1]}),
        );

        testColl.drop();
        foreignColl.drop();

        assert.commandWorked(
            testColl.insertMany([
                {_id: 1, shardKey: 0, x: "ow"},
                {_id: 2, shardKey: 0, x: "now", y: "lorem"},
                {_id: 11, shardKey: 100, x: "brown", y: "ipsum"},
                {_id: 12, shardKey: 100, x: "cow", y: "lorem ipsum"},
            ]),
        );

        createSearchIndex(testColl, {
            name: indexName,
            definition: {mappings: {dynamic: true}},
        });
    });

    after(function () {
        dropSearchIndex(testColl, {name: indexName});
        testColl.drop();
        foreignColl.drop();
    });

    it("writes $$SEARCH_META into every $out document", function () {
        const cursor = testColl.aggregate([
            {$search: searchQuery},
            {$project: {_id: 1, meta: "$$SEARCH_META"}},
            {$out: foreignColl.getName()},
        ]);
        assert.eq([], cursor.toArray());

        assert.eq(foreignColl.find().sort({_id: 1}).toArray(), [
            {_id: 1, meta: expectedMeta},
            {_id: 2, meta: expectedMeta},
            {_id: 11, meta: expectedMeta},
            {_id: 12, meta: expectedMeta},
        ]);
    });
});
