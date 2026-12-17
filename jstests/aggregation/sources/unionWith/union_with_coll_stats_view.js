/**
 * Test that a view whose pipeline contains a $unionWith whose sub-pipeline starts with $collStats
 * can be queried. This is a regression test for SERVER-137654, where the $collStats spec held a
 * non-owning view into BSON owned on the stack, leading to a use-after-free.
 *
 * @tags: [
 *   assumes_unsharded_collection,
 *   # TODO(SERVER-138551): a $unionWith with a $collStats sub-pipeline is not yet supported when
 *   # the aggregation runs through mongos, so keep this out of the sharded passthroughs.
 *   assumes_against_mongod_not_mongos,
 *   requires_collstats,
 * ]
 */
import {before, describe, it} from "jstests/libs/mochalite.js";

const testDB = db.getSiblingDB(jsTestName());

const nBaseDocs = 2;
const nForeignDocs = 3;

// The two $collStats options that used to retain a dangling BSON reference (see SERVER-137654).
const collStatsOptions = ["count", "queryExecStats"];

// Asserts that 'results' are the base collection's documents followed by the single document
// produced by the $collStats sub-pipeline.
function checkResults(results, option, baseDocs, foreignColl) {
    assert.eq(results.length, nBaseDocs + 1, () => tojson(results));

    // $unionWith exhausts the source (base) pipeline before iterating the sub-pipeline. The base
    // documents come from an unsorted collection scan, so their relative order is unspecified.
    assert.sameMembers(
        results.slice(0, nBaseDocs),
        baseDocs,
        "unexpected base documents",
        undefined,
        {
            results,
        },
    );

    const collStatsDoc = results[nBaseDocs];
    assert.eq(collStatsDoc.ns, foreignColl.getFullName(), () => tojson(collStatsDoc));
    if (option === "count") {
        assert.eq(collStatsDoc.count, nForeignDocs, () => tojson(collStatsDoc));
    } else {
        assert(
            collStatsDoc.hasOwnProperty("queryExecStats"),
            () => "Missing queryExecStats in " + tojson(collStatsDoc),
        );
    }
}

describe("$unionWith with a $collStats sub-pipeline in a view definition", () => {
    for (const option of collStatsOptions) {
        describe(`with ${option}`, () => {
            const baseColl = testDB[`base_${option}`];
            const foreignColl = testDB[`foreign_${option}`];
            const viewName = `view_${option}`;
            let baseDocs;

            before(() => {
                for (const coll of [baseColl, foreignColl]) {
                    coll.drop();
                }
                testDB[viewName].drop();

                baseDocs = [];
                for (let i = 0; i < nBaseDocs; i++) {
                    baseDocs.push({_id: i, a: i});
                }
                assert.commandWorked(baseColl.insertMany(baseDocs));

                const foreignDocs = [];
                for (let i = 0; i < nForeignDocs; i++) {
                    foreignDocs.push({_id: i, x: i});
                }
                assert.commandWorked(foreignColl.insertMany(foreignDocs));

                assert.commandWorked(
                    testDB.createView(viewName, baseColl.getName(), [
                        {
                            $unionWith: {
                                coll: foreignColl.getName(),
                                pipeline: [{$collStats: {[option]: {}}}],
                            },
                        },
                    ]),
                );
            });

            it("find() returns the base documents and the $collStats document", () => {
                checkResults(testDB[viewName].find().toArray(), option, baseDocs, foreignColl);
            });

            it("aggregate() returns the base documents and the $collStats document", () => {
                checkResults(testDB[viewName].aggregate().toArray(), option, baseDocs, foreignColl);
            });
        });
    }
});
