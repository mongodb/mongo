/**
 * Verify the query shape and metrics that are outputted by $queryStats for $search and $searchMeta
 * queries with real mongot.
 *
 * Shape tests use an empty collection so query stats are collected without needing actual search
 * results. Metric tests use a populated collection with a search index.
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {createSearchIndex, dropSearchIndex} from "jstests/libs/query_integration_search/search.js";
import {
    assertAggregatedMetricsSingleExec,
    getLatestQueryStatsEntry,
    getQueryStats,
    resetQueryStatsStore,
} from "jstests/libs/query/query_stats_utils.js";

TestData.pinToSingleMongos = true;

const collName = jsTestName();
const coll = db.getCollection(collName);

const searchQuery = {
    index: jsTestName() + "_index",
    text: {query: "cakes", path: "title"},
};

const populatedColl = db.getCollection(jsTestName() + "_populated");
const populatedCollName = populatedColl.getName();
const populatedIndexName = jsTestName() + "_populated_index";
// Matches 2 of the 3 documents in the populated collection.
const populatedQuery = {index: populatedIndexName, text: {query: "cakes", path: "title"}};

describe("$search query stats", function () {
    before(function () {
        coll.drop();
        populatedColl.drop();

        // Create the collection so it has a UUID (required by real mongot). Insert and delete a
        // document to establish the collection.
        assert.commandWorked(coll.insertOne({_id: "temp"}));
        assert.commandWorked(coll.deleteOne({_id: "temp"}));

        assert.commandWorked(
            populatedColl.insertMany([
                {_id: 1, title: "cakes"},
                {_id: 2, title: "cookies and cakes"},
                {_id: 3, title: "vegetables"},
            ]),
        );
        createSearchIndex(populatedColl, {
            name: populatedIndexName,
            definition: {mappings: {dynamic: false, fields: {title: {type: "string"}}}},
        });

        // Reset state to prevent failures in burn_in tests which repeatedly run this test and
        // expect the execCount to be 1.
        resetQueryStatsStore(db.getMongo(), "1MB");
        assert.commandWorked(db.adminCommand({setParameter: 1, internalQueryStatsSampleRate: 1}));
    });

    after(function () {
        assert.commandWorked(db.adminCommand({setParameter: 1, internalQueryStatsSampleRate: 0}));
        dropSearchIndex(populatedColl, {name: populatedIndexName});
        populatedColl.drop();
        coll.drop();
    });

    // Confirm $search and $searchMeta are both serialized as a single literal object.
    for (const stageName of ["$search", "$searchMeta"]) {
        it(`should anonymize the ${stageName} stage as one object`, function () {
            resetQueryStatsStore(db.getMongo(), "1MB");

            assert.commandWorked(
                db.runCommand({
                    aggregate: collName,
                    pipeline: [{[stageName]: searchQuery}],
                    cursor: {},
                }),
            );

            const stats = getLatestQueryStatsEntry(db.getMongo(), {collName});
            assert.eq(stats.key.queryShape.pipeline, [{[stageName]: "?object"}], stats);
            // The collection is empty, so no documents are examined.
            assertAggregatedMetricsSingleExec(stats, {docsExamined: 0, keysExamined: 0});
        });

        it(`should group repeated ${stageName} executions into a single shape`, function () {
            resetQueryStatsStore(db.getMongo(), "1MB");

            const numExecs = 3;
            for (let i = 0; i < numExecs; i++) {
                // Test with different literals to confirm they don't affect the anonymized shape.
                const query = Object.assign({}, searchQuery, {
                    text: {query: "cakes" + i, path: "title"},
                });
                assert.commandWorked(
                    db.runCommand({
                        aggregate: collName,
                        pipeline: [{[stageName]: query}],
                        cursor: {},
                    }),
                );
            }

            const stats = getQueryStats(db, {collName});
            assert.eq(stats.length, 1, stats);
            assert.eq(stats[0].key.queryShape.pipeline, [{[stageName]: "?object"}], stats[0]);
            assert.eq(stats[0].metrics.execCount, numExecs, stats[0]);
        });
    }

    it("should count the documents $search looks up", function () {
        resetQueryStatsStore(db.getMongo(), "1MB");
        assert.eq(populatedColl.aggregate([{$search: populatedQuery}]).itcount(), 2);

        const stats = getLatestQueryStatsEntry(db.getMongo(), {collName: populatedCollName});
        assert.eq(stats.key.queryShape.pipeline, [{$search: "?object"}], stats);
        assertAggregatedMetricsSingleExec(stats, {docsExamined: 2, keysExamined: 2});
    });

    it("should not count documents for $searchMeta", function () {
        resetQueryStatsStore(db.getMongo(), "1MB");
        assert.eq(populatedColl.aggregate([{$searchMeta: populatedQuery}]).itcount(), 1);

        const stats = getLatestQueryStatsEntry(db.getMongo(), {collName: populatedCollName});
        assert.eq(stats.key.queryShape.pipeline, [{$searchMeta: "?object"}], stats);
        assertAggregatedMetricsSingleExec(stats, {docsExamined: 0, keysExamined: 0});
    });
});
