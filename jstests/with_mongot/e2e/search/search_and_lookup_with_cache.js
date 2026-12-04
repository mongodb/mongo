/**
 * Tests that a pipeline with $search followed by $lookup returns correct results when it is run
 * again and planned from the cache.
 */

import {assertArrayEq} from "jstests/aggregation/extras/utils.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {createSearchIndex, dropSearchIndex} from "jstests/libs/query_integration_search/search.js";

const coll = db.getCollection(jsTestName());
const foreignColl = db.getCollection(jsTestName() + "_foreign");
const indexName = jsTestName() + "_index";
const pipeline = [
    {$search: {index: indexName, text: {query: "apple", path: "name"}, count: {type: "total"}}},
    {$addFields: {score: {$meta: "searchScore"}, searchMeta: "$$SEARCH_META"}},
    {$lookup: {from: foreignColl.getName(), localField: "name", foreignField: "name", as: "match"}},
    {$project: {_id: 1, score: 1, searchMeta: 1, "match._id": 1}},
];
const searchMeta = {count: {total: NumberLong(2)}};
const expected = [
    {_id: 1, searchMeta, match: [{_id: "foreign_apple_jam"}]},
    {_id: 2, searchMeta, match: []},
];

describe("$search followed by $lookup planned from the cache", function () {
    before(function () {
        coll.drop();
        foreignColl.drop();

        assert.commandWorked(
            foreignColl.insertMany([
                {_id: "foreign_apple_jam", name: "apple jam"},
                {_id: "foreign_foo", name: "foo"},
            ]),
        );
        assert.commandWorked(
            coll.insertMany([
                {_id: 1, name: "apple jam"},
                {_id: 2, name: "apple blueberry jam"},
                {_id: 3, name: "grape jelly"},
            ]),
        );

        createSearchIndex(coll, {
            name: indexName,
            definition: {mappings: {dynamic: false, fields: {name: {type: "string"}}}},
        });
    });

    after(function () {
        dropSearchIndex(coll, {name: indexName});
        coll.drop();
        foreignColl.drop();
    });

    it("returns the same results on repeated runs", function () {
        // The repeated runs exercise planning from the cache.
        for (let i = 0; i < 3; i++) {
            const results = coll.aggregate(pipeline).toArray();
            assertArrayEq({
                actual: results.map(({_id, searchMeta, match}) => ({_id, searchMeta, match})),
                expected,
            });
            // Scores depend on the analyzer, so only assert that the $meta expression resolves.
            for (const doc of results) {
                assert.gt(doc.score, 0, doc);
            }
        }
    });
});
