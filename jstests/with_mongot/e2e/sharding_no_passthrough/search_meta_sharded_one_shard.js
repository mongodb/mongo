/**
 * Tests that $searchMeta and $$SEARCH_META work on a sharded collection whose only chunk lives on
 * one shard, so the other shard holds no data for it.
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
const coll = testDb.getCollection(collName);

const indexName = jsTestName() + "_index";
const searchQuery = {
    index: indexName,
    facet: {
        operator: {range: {path: "year", gte: 2000, lt: 2100}},
        facets: {genres: {type: "string", path: "genre"}},
    },
    count: {type: "total"},
};
const expectedMeta = {
    count: {total: NumberLong(3)},
    facet: {
        genres: {
            buckets: [
                {_id: "Drama", count: NumberLong(2)},
                {_id: "Comedy", count: NumberLong(1)},
            ],
        },
    },
};

describe("$searchMeta on a sharded collection with a single chunk", function () {
    before(function () {
        const shardNames = getShardNames(testDb.getMongo());
        assert.gte(shardNames.length, 2, "Test requires at least 2 shards");

        assert.commandWorked(
            testDb.adminCommand({enableSharding: testDb.getName(), primaryShard: shardNames[0]}),
        );

        coll.drop();
        assert.commandWorked(
            coll.insertMany([
                {_id: 1, year: 2001, genre: "Drama"},
                {_id: 2, year: 2002, genre: "Comedy"},
                {_id: 3, year: 2003, genre: "Drama"},
            ]),
        );

        // Shard by '_id' without splitting, so the collection has a single chunk.
        assert.commandWorked(
            testDb.adminCommand({shardCollection: coll.getFullName(), key: {_id: 1}}),
        );
        // TODO SERVER-103012: Remove this round trip once the search index helpers skip shards
        // that don't have the collection. Moving the chunk to shard 1 and back leaves an empty
        // local copy there, so shard 1 has a collection UUID when the index is created.
        for (const shard of [shardNames[1], shardNames[0]]) {
            assert.commandWorked(
                testDb.adminCommand({
                    moveChunk: coll.getFullName(),
                    find: {_id: 1},
                    to: shard,
                    _waitForDelete: true,
                }),
            );
        }
        const chunks = testDb
            .getSiblingDB("config")
            .chunks.find({uuid: testDb.getCollectionInfos({name: collName})[0].info.uuid})
            .toArray();
        assert.eq(chunks.length, 1, chunks);
        assert.eq(chunks[0].shard, shardNames[0], chunks);

        createSearchIndex(coll, {
            name: indexName,
            definition: {
                mappings: {
                    dynamic: false,
                    fields: {year: {type: "number"}, genre: {type: "stringFacet"}},
                },
            },
        });
    });

    after(function () {
        dropSearchIndex(coll, {name: indexName});
        coll.drop();
    });

    it("$searchMeta returns the metadata", function () {
        assert.eq(coll.aggregate([{$searchMeta: searchQuery}]).toArray(), [expectedMeta]);
    });

    it("$search exposes the metadata through $$SEARCH_META", function () {
        const results = coll
            .aggregate([
                {$search: searchQuery},
                {$project: {meta: "$$SEARCH_META"}},
                {$sort: {_id: 1}},
            ])
            .toArray();
        assert.eq(
            results,
            [1, 2, 3].map((_id) => ({_id, meta: expectedMeta})),
        );
    });
});
